#pragma once
#include <cstdint>

namespace sim_priority {

constexpr int kEnterDepth = 2;          // the host's pacing target: deeper and it slows the world for this PC
constexpr uint64_t kEnterMs = 1500;     // that deep this long without a break: really behind (not network jitter)
constexpr uint64_t kReleaseMs = 10000;  // the queue at 1 or less this long: frames free again (long: no flip-flop)
// The host's tick rate decides whether anyone waits for this PC: at full speed (62.5) nobody does, so frames are never
// held, whatever the queue (lp4_all_ab60: a 4 LP client already at the host's full rate had its frames held 165 -> 87
// fps by a jitter queue of 2). Below kPacedRate the host is slower than full speed (pacing the world down, or slow
// itself): frames are held once the queue has stayed at the pacing target for kEnterMs, released after kFullForMs at
// kFullRate or more, or kReleaseMs at a queue of 1 or less.
constexpr double kPacedRate = 58.0, kFullRate = 61.0;
constexpr uint64_t kFullForMs = 10000;

struct Decider {
    bool behind = false;
    uint64_t deep_since = 0, shallow_since = 0, full_since = 0;
    // now_ms: a monotonic clock; have_depth: this PC reported a queue depth within the last second (a client in a game);
    // host_rate: the host's ticks per second lately (< 0 unknown: the queue alone decides)
    bool update(uint64_t now_ms, bool have_depth, int depth, bool sim_on_render_thread, double host_rate = -1.0)
    {
        const uint64_t now = now_ms ? now_ms : 1;
        if (!have_depth || sim_on_render_thread) {
            behind = false, deep_since = shallow_since = full_since = 0;
            return behind;
        }
        if (host_rate >= kFullRate) {
            if (!full_since) full_since = now;
            if (behind && now - full_since >= kFullForMs) behind = false, deep_since = 0;
        } else {
            full_since = 0;
        }
        const bool paced = host_rate < 0 || host_rate < kPacedRate;
        if (depth >= kEnterDepth) {
            shallow_since = 0;
            if (!deep_since) deep_since = now;
            if (paced && now - deep_since >= kEnterMs) behind = true;
        } else {
            deep_since = 0;
            if (depth <= 1) {
                if (!shallow_since) shallow_since = now;
                if (behind && now - shallow_since >= kReleaseMs) behind = false;
            }
        }
        return behind;
    }
};

// Microseconds to wait before this present so frames come at most every interval_us; updates last_us.
inline int64_t wait_us(int64_t now_us, int64_t& last_us, int64_t interval_us)
{
    if (interval_us <= 0 || last_us <= 0 || now_us - last_us >= interval_us || now_us < last_us) {
        last_us = now_us;
        return 0;
    }
    const int64_t w = last_us + interval_us - now_us;
    last_us += interval_us;
    return w;
}

} // namespace sim_priority
