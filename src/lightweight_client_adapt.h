#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>

namespace lightweight_client {

struct AdaptConfig {
    bool on = true;
    double base_far_m = 1200.0, min_far_m = 400.0;
    int behind_ticks = 12, caught_up_ticks = 3;
    uint32_t shrink_after_s = 2, shrink_hold_s = 6, grow_after_s = 15, hold_s = 5;
    uint32_t hull_every = 2, hull_every_behind = 4; // at level 0 / at any shrunk level
    uint32_t logic_every_behind = 2;               // running mid-range vehicles' logic at any shrunk level (1 at level 0)
    double slow_tick_ms = 14.5, fast_tick_ms = 12.0; // this PC's simulate per tick: behind at or above / kept up at or below
};

struct Adapt {
    uint32_t level = 0;
    uint32_t behind_s = 0, ok_s = 0;
    uint32_t since_change_s = 1000;
};

inline double level_far(const AdaptConfig& c, uint32_t level)
{
    return std::max(c.min_far_m, c.base_far_m * std::pow(0.75, double(level)));
}
// The first level at min_far_m (every level past it is the same distance).
inline uint32_t max_level(const AdaptConfig& c)
{
    uint32_t l = 0;
    while (l < 16 && level_far(c, l) > c.min_far_m) l++;
    return l;
}
// near_m that goes with a far_m: 5/6 of it (1200 -> 1000), at least 100 m and below far_m.
inline double level_near(double far_m) { return std::max(100.0, far_m * 5.0 / 6.0); }
inline uint32_t level_hull_every(const AdaptConfig& c, uint32_t level) { return level ? c.hull_every_behind : c.hull_every; }
inline uint32_t level_logic_every(const AdaptConfig& c, uint32_t level) { return level ? c.logic_every_behind : 1; }

// Once per second with the backlog in host ticks (-1 = not known) and this PC's average simulate time per tick over the
// second (-1 = not known); both unknown: hold. Returns true when the level changed.
inline bool adapt_second(Adapt& a, const AdaptConfig& c, int backlog, double tick_ms = -1.0)
{
    if (!c.on) {
        const bool changed = a.level != 0;
        a = Adapt{};
        return changed;
    }
    if (a.since_change_s < 1000000) a.since_change_s++;
    if (backlog < 0 && tick_ms < 0) {
        a.behind_s = a.ok_s = 0;
        return false;
    }
    const bool slow = tick_ms >= c.slow_tick_ms, fast = tick_ms < 0 || tick_ms <= c.fast_tick_ms;
    if (backlog >= c.behind_ticks || slow) {
        a.behind_s++;
        a.ok_s = 0;
    } else if (backlog >= 0 && backlog <= c.caught_up_ticks && fast) { // an unknown backlog never counts as kept up
        a.ok_s++;
        a.behind_s = 0;
    } else {
        a.behind_s = a.ok_s = 0;
    }
    if (a.behind_s >= c.shrink_after_s && a.since_change_s >= c.shrink_hold_s && a.level < max_level(c)) {
        a.level++;
        a.since_change_s = a.behind_s = 0;
        return true;
    }
    if (a.ok_s >= c.grow_after_s && a.since_change_s >= c.hold_s && a.level > 0) {
        a.level--;
        a.since_change_s = a.ok_s = 0;
        return true;
    }
    return false;
}

inline bool adapt_config_valid(const AdaptConfig& c)
{
    return std::isfinite(c.base_far_m) && std::isfinite(c.min_far_m) && c.min_far_m >= 150.0 && c.min_far_m <= c.base_far_m &&
           c.behind_ticks > c.caught_up_ticks && c.caught_up_ticks >= 0 && c.hull_every >= 1 && c.hull_every <= 8 &&
           c.hull_every_behind >= c.hull_every && c.hull_every_behind <= 8 && c.shrink_after_s >= 1 && c.grow_after_s >= 1 &&
           c.logic_every_behind >= 1 && c.logic_every_behind <= 4 && std::isfinite(c.slow_tick_ms) &&
           std::isfinite(c.fast_tick_ms) && c.fast_tick_ms > 0 && c.fast_tick_ms < c.slow_tick_ms;
}

} // namespace lightweight_client
