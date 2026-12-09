#pragma once
#include <algorithm>
#include <cstdint>
#include <deque>
#include <map>
#include <utility>
#include <vector>

namespace slow_kick {

struct Report {
    uint64_t steam_id;
    int backlog; // ticks behind beyond the client's jitter buffer, as it reported
};
struct Sample {
    uint32_t at_ms; // GetTickCount
    int tick;       // the host's tick counter
    bool paced;     // host pacing had the tick period above the game's 16 ms
    std::vector<Report> reports;
    double waited_ms = 0; // host pacing's time spent waiting for players so far (it only grows)
    uint64_t holding = 0; // the player host pacing held the world for at this sample (0: nobody)
};
struct Verdict {
    uint64_t steam_id = 0; // 0: nobody
    double world_tps = 0, average_behind = 0;
    double holding_share = 0; // of the window's samples, the blamed player held the world in this many
    double unpaced_tps = 0;  // the world's speed over the time pacing did not wait
    bool host_bound = false; // under the floor even without the waiting: the host itself is the limit, nobody blamed
};

// samples: oldest first. Nothing until they span window_ms.
inline Verdict decide(const std::deque<Sample>& samples, uint32_t window_ms, double kick_tps, int target_ticks)
{
    Verdict v;
    if (samples.size() < 2 || kick_tps <= 0) return v;
    const Sample &first = samples.front(), &last = samples.back();
    const uint32_t span = last.at_ms - first.at_ms;
    if (span < window_ms || span == 0) return v;
    v.world_tps = (last.tick - first.tick) * 1000.0 / double(span);
    for (const auto& s : samples)
        if (!s.paced) return v;
    if (v.world_tps >= kick_tps) return v;
    const double own_ms = double(span) - std::max(0.0, last.waited_ms - first.waited_ms);
    v.unpaced_tps = own_ms > 0 ? (last.tick - first.tick) * 1000.0 / own_ms : 1e9;
    if (v.unpaced_tps < kick_tps) {
        v.host_bound = true;
        return v;
    }
    (void)target_ticks;
    std::map<uint64_t, std::pair<long long, size_t>> sum; // steam id -> (backlog sum, samples reported)
    std::map<uint64_t, size_t> held;                        // steam id -> samples it held the world in
    for (const auto& s : samples) {
        for (const auto& r : s.reports) {
            auto& e = sum[r.steam_id];
            e.first += std::max(0, r.backlog);
            e.second++;
        }
        if (s.holding) held[s.holding]++;
    }
    const size_t n = samples.size();
    size_t most = 0;
    for (const auto& [id, h] : held) {
        const auto e = sum.find(id);
        if (!id || e == sum.end() || e->second.second * 10 < n * 9) continue; // reported in 90% of the window
        if (h * 2 >= n && h > most) {
            most = h;
            v.steam_id = id;
            v.average_behind = double(e->second.first) / double(n);
        }
    }
    v.holding_share = double(most) / double(n);
    return v;
}

} // namespace slow_kick
