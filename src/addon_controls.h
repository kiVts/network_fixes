#pragma once
// Temporary changes addon scripts make to Network Fixes (addon_api.cpp: swml.network_fixes.*). Pure code: the settings
// file gives the base, each change lasts a set time and the newest one wins field by field; the caller passes the time
// and takes a lock.
#include <algorithm>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace addon_controls {

enum class KickMode { off, observe, kick };

struct KickPolicy {
    KickMode mode = KickMode::off;
    double minimum_world_tps = 30; // kick_slow_players_tps (30 when the setting is 0 = off)
    int observation_seconds = 30;  // kick_slow_players_seconds
};
struct KickPatch {
    std::optional<KickMode> mode;
    std::optional<double> minimum_world_tps;
    std::optional<int> observation_seconds;
};

struct Pacing {
    bool include_vanilla_players = false; // host_pacing_for_vanilla
    int max_tick_ms = 33;
    int max_catchup_tick_ms = 40;
};
struct PacingPatch {
    std::optional<bool> include_vanilla_players;
    std::optional<int> max_tick_ms;
    std::optional<int> max_catchup_tick_ms;
};

// The same limits as the settings file.
constexpr int kMinSeconds = 1, kMaxSeconds = 600;
constexpr double kMinTps = 1, kMaxTps = 62;
constexpr int kMinObservation = 10, kMaxObservation = 600;
constexpr int kMinTickMs = 17, kMaxTickMs = 50;
constexpr size_t kMaxActive = 64; // per mod; the oldest goes when a script keeps adding

inline int clamp_seconds(double s) { return int(std::clamp(s, double(kMinSeconds), double(kMaxSeconds))); }
inline KickPatch clamp(KickPatch p)
{
    if (p.minimum_world_tps) p.minimum_world_tps = std::clamp(*p.minimum_world_tps, kMinTps, kMaxTps);
    if (p.observation_seconds) p.observation_seconds = std::clamp(*p.observation_seconds, kMinObservation, kMaxObservation);
    return p;
}
inline PacingPatch clamp(PacingPatch p)
{
    if (p.max_tick_ms) p.max_tick_ms = std::clamp(*p.max_tick_ms, kMinTickMs, kMaxTickMs);
    if (p.max_catchup_tick_ms) p.max_catchup_tick_ms = std::clamp(*p.max_catchup_tick_ms, kMinTickMs, kMaxTickMs);
    return p;
}

enum class Kind { kick_policy, kick_hold, pacing };

struct Item {
    uint64_t handle;
    Kind kind;
    uint64_t until_ms;
    KickPatch kick;
    int peer_id = -1; // kick_hold
    PacingPatch pacing;
};

class Registry {
public:
    // Each returns the new handle (never 0).
    uint64_t add_kick_policy(const KickPatch& p, double seconds, uint64_t now) { return add({0, Kind::kick_policy, until(seconds, now), clamp(p), -1, {}}); }
    uint64_t add_kick_hold(int peer_id, double seconds, uint64_t now) { return add({0, Kind::kick_hold, until(seconds, now), {}, peer_id, {}}); }
    uint64_t add_pacing(const PacingPatch& p, double seconds, uint64_t now) { return add({0, Kind::pacing, until(seconds, now), {}, -1, clamp(p)}); }

    // false: no such handle (released or expired already).
    bool release(uint64_t handle)
    {
        auto it = std::find_if(items_.begin(), items_.end(), [&](const Item& i) { return i.handle == handle; });
        if (it == items_.end()) return false;
        changed(it->kind);
        items_.erase(it);
        return true;
    }
    // Drops what ran out; returns them (for the log).
    std::vector<Item> expire(uint64_t now)
    {
        std::vector<Item> gone;
        for (auto it = items_.begin(); it != items_.end();) {
            if (now >= it->until_ms) {
                changed(it->kind);
                gone.push_back(*it);
                it = items_.erase(it);
            } else {
                ++it;
            }
        }
        return gone;
    }

    KickPolicy kick_policy(KickPolicy base) const
    {
        for (const Item& i : items_) { // oldest first: the newest wins
            if (i.kind != Kind::kick_policy) continue;
            if (i.kick.mode) base.mode = *i.kick.mode;
            if (i.kick.minimum_world_tps) base.minimum_world_tps = *i.kick.minimum_world_tps;
            if (i.kick.observation_seconds) base.observation_seconds = *i.kick.observation_seconds;
        }
        return base;
    }
    bool kick_held(int peer_id) const
    {
        return std::any_of(items_.begin(), items_.end(), [&](const Item& i) { return i.kind == Kind::kick_hold && i.peer_id == peer_id; });
    }
    std::vector<int> held_peers() const
    {
        std::vector<int> out;
        for (const Item& i : items_)
            if (i.kind == Kind::kick_hold) out.push_back(i.peer_id);
        return out;
    }
    Pacing pacing(Pacing base) const
    {
        for (const Item& i : items_) {
            if (i.kind != Kind::pacing) continue;
            if (i.pacing.include_vanilla_players) base.include_vanilla_players = *i.pacing.include_vanilla_players;
            if (i.pacing.max_tick_ms) base.max_tick_ms = *i.pacing.max_tick_ms;
            if (i.pacing.max_catchup_tick_ms) base.max_catchup_tick_ms = *i.pacing.max_catchup_tick_ms;
        }
        base.max_catchup_tick_ms = std::max(base.max_catchup_tick_ms, base.max_tick_ms); // as the settings file
        return base;
    }
    // Changes whenever an item is added, released or expires.
    uint64_t revision() const { return revision_; }
    uint64_t kick_revision() const { return kick_revision_; }
    size_t size() const { return items_.size(); }

private:
    static uint64_t until(double seconds, uint64_t now) { return now + uint64_t(clamp_seconds(seconds)) * 1000; }
    uint64_t add(Item i)
    {
        if (items_.size() >= kMaxActive) {
            changed(items_.front().kind);
            items_.erase(items_.begin());
        }
        i.handle = ++next_;
        changed(i.kind);
        items_.push_back(i);
        return i.handle;
    }
    void changed(Kind k)
    {
        ++revision_;
        if (k == Kind::kick_policy) ++kick_revision_;
    }
    std::vector<Item> items_;
    uint64_t next_ = 0, revision_ = 0, kick_revision_ = 0;
};

inline const char* mode_name(KickMode m) { return m == KickMode::kick ? "kick" : m == KickMode::observe ? "observe" : "off"; }
inline std::optional<KickMode> parse_mode(const char* s, size_t n)
{
    auto is = [&](const char* w) { return std::char_traits<char>::length(w) == n && std::equal(s, s + n, w); };
    if (is("off")) return KickMode::off;
    if (is("observe")) return KickMode::observe;
    if (is("kick")) return KickMode::kick;
    return std::nullopt;
}

} // namespace addon_controls
