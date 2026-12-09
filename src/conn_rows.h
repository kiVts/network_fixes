#pragma once
// Connection rows (conn_rows.cpp): the tracking behind the "rows:" lines, without game memory, so it can be tested.
#include <cstdint>
#include <cstdio>
#include <functional>
#include <map>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

namespace conn_rows {

struct Row {
    const void* object;
    int16_t id;
    uint64_t steam;
    bool unnamed;   // the game's placeholder name "unnamed client"
    bool player;    // from the player list (the session's second list), not the connection rows
};

inline std::string steam_tail(uint64_t steam)
{
    char b[16];
    snprintf(b, sizeof b, "..%04u", unsigned(steam % 10000));
    return b;
}

class Tracker {
public:
    static constexpr uint64_t kUnnamedMs = 10000; // a row still "unnamed client" after this: reported
    static constexpr int kLinesPerWindow = 20;    // event lines per 60 s; more only counted in the summary
    using Log = std::function<void(const std::string&)>;

    explicit Tracker(Log log) : log_(std::move(log)) {}

    // One look at the session's rows (both lists) at `now` ms. Row id 0 is the session's own (host / local) row.
    void scan(const std::vector<Row>& rows, uint64_t now)
    {
        if (!window_start_) window_start_ = now;
        for (auto& [obj, t] : tracks_) t.seen = false;
        std::map<int, std::vector<const void*>> by_id[2];
        for (const Row& r : rows) {
            if (r.id == 0) continue;
            by_id[r.player][r.id].push_back(r.object);
            if (r.player) continue;
            auto it = tracks_.find(r.object);
            if (it != tracks_.end() && (it->second.id != r.id || it->second.steam != r.steam)) {
                closed(it->second, now); // the same memory, another connection
                tracks_.erase(it);
                it = tracks_.end();
            }
            if (it == tracks_.end()) {
                it = tracks_.emplace(r.object, Track{r.id, r.steam, now}).first;
                ++opened_;
            }
            Track& t = it->second;
            t.seen = true;
            if (r.unnamed && !t.reported && !t.named && now - t.first >= kUnnamedMs) {
                t.reported = true;
                ++unnamed_;
                line("rows: connection id " + std::to_string(t.id) + " (steam " + steam_tail(t.steam) + ") still unnamed after " +
                     std::to_string((now - t.first) / 1000) + " s (no game handshake with a name)");
            }
            if (!r.unnamed && !t.named) {
                t.named = true;
                if (t.reported)
                    line("rows: connection id " + std::to_string(t.id) + " (steam " + steam_tail(t.steam) + ") named after " +
                         std::to_string((now - t.first) / 1000) + " s");
                else ++named_;
            }
        }
        for (auto it = tracks_.begin(); it != tracks_.end();) {
            if (it->second.seen) { ++it; continue; }
            closed(it->second, now);
            it = tracks_.erase(it);
        }
        // One id on several rows of a list: one connection listed several times (ids are never reused).
        std::set<std::pair<int, int>> dup_now;
        for (int list = 0; list < 2; ++list)
            for (auto& [id, objs] : by_id[list]) {
                if (objs.size() < 2) continue;
                dup_now.insert({list, id});
                if (dups_.count({list, id})) continue;
                std::set<const void*> distinct(objs.begin(), objs.end());
                line("rows: id " + std::to_string(id) + " is on " + std::to_string(objs.size()) + (list ? " player rows" : " connection rows") +
                     " (" + (distinct.size() == 1 ? "the same row object each time" : std::to_string(distinct.size()) + " row objects") + ")");
            }
        for (auto& d : dups_)
            if (!dup_now.count(d))
                line("rows: id " + std::to_string(d.second) + " is on one " + (d.first ? "player" : "connection") + " row again");
        dups_ = dup_now;
        if (now - window_start_ >= 60000) {
            int unnamed_now = 0;
            for (auto& [obj, t] : tracks_) unnamed_now += t.reported && !t.named;
            if (opened_ > named_ || unnamed_ || closed_unnamed_ || unnamed_now || !dups_.empty() || suppressed_)
                log_("rows 60s: " + std::to_string(opened_) + " connections opened, " + std::to_string(named_) + " named within " +
                     std::to_string(kUnnamedMs / 1000) + " s, " + std::to_string(unnamed_) + " still unnamed after it, " +
                     std::to_string(closed_unnamed_) + " closed without a name; now " + std::to_string(tracks_.size()) +
                     " connection rows, " + std::to_string(unnamed_now) + " unnamed, " + std::to_string(dups_.size()) +
                     " ids on several rows" + (suppressed_ ? "; " + std::to_string(suppressed_) + " lines not logged" : ""));
            window_start_ = now;
            opened_ = named_ = unnamed_ = closed_unnamed_ = lines_ = suppressed_ = 0;
        }
    }

private:
    struct Track {
        int16_t id;
        uint64_t steam;
        uint64_t first;
        bool reported = false, named = false, seen = true;
    };
    void closed(const Track& t, uint64_t now)
    {
        if (!t.reported || t.named) return;
        ++closed_unnamed_;
        line("rows: connection id " + std::to_string(t.id) + " (steam " + steam_tail(t.steam) + ") closed after " +
             std::to_string((now - t.first) / 1000) + " s without a name");
    }
    void line(const std::string& s)
    {
        if (lines_ >= kLinesPerWindow) { ++suppressed_; return; }
        ++lines_;
        log_(s);
    }
    Log log_;
    std::unordered_map<const void*, Track> tracks_;
    std::set<std::pair<int, int>> dups_;
    uint64_t window_start_ = 0;
    int opened_ = 0, named_ = 0, unnamed_ = 0, closed_unnamed_ = 0, lines_ = 0, suppressed_ = 0;
};

} // namespace conn_rows
