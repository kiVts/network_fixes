#pragma once
#include <cmath>
#include <cstdint>

namespace stream_delay {

constexpr uint32_t kKeepalive = 0x4000;  // the host's parked-vehicle interval starts here (0x4000 + id & 0x3ff)
constexpr double kGameWeight = 0.001;    // the game's own easing per call
constexpr double kDown = 1.0, kUp = 0.5; // ticks per call, at most
constexpr double kDownRate = 0.05, kUpRate = 0.2; // share of the difference per call (rising faster: never run ahead)
constexpr double kMinStep = 0.02;        // ticks per call, at least (lands on the target)
constexpr double kCapSlack = 4.0;        // ticks the delay may sit above the newest pose's bound before it is capped
constexpr double kDefault = 10.0;        // a body whose poses so far are all keepalives
constexpr double kFastShare = 0.1;       // above the newest pose's bound: that share of the excess per call,
constexpr double kFastMax = 6.0;         // at least kDown, at most this (a 150 m/s vehicle: 15 m in a tick, while far)

inline bool usable(double d) { return std::isfinite(d) && d > 0.0 && d < double(kKeepalive); }

// One easing step of the delay d toward target (ticks).
inline double step(double d, double target)
{
    if (!usable(d)) return target;
    const double diff = target - d;
    const double game = std::fabs(diff * kGameWeight);
    const double rate = std::fabs(diff) * (diff < 0 ? kDownRate : kUpRate);
    const double cap = diff < 0 ? kDown : kUp;
    const double limit = rate < kMinStep ? kMinStep : rate > cap ? cap : rate;
    const double mag = game > limit ? game : limit;
    if (mag >= std::fabs(diff)) return target;
    return d + (diff < 0 ? -mag : mag);
}

// The delay the game's sampler uses for a body: count = poses buffered, delays = the poses' delay values newest first
// (available of them), smoothed = the body's eased delay (updated as the game does: not with fewer than 2 poses).
inline double delay(uint32_t count, const uint32_t* delays, uint32_t available, double& smoothed)
{
    if (count == 0) return 1.0; // the game's value with nothing buffered
    double target = -1;
    for (uint32_t i = 0; i < available; i++)
        if (delays[i] < kKeepalive) {
            target = double(delays[i]);
            break;
        }
    if (count == 1) {
        if (available && delays[0] < kKeepalive) return double(delays[0]); // the game: the only pose's value, not eased
        return usable(smoothed) ? smoothed : kDefault;
    }
    if (target < 0) { // keepalives only: hold where it is
        if (!usable(smoothed)) smoothed = kDefault;
        return smoothed;
    }
    smoothed = step(smoothed, target);
    return smoothed;
}

// The bound above: local = the tick the client draws at, ticks = the buffered poses' host ticks newest first (as
// delays). Applied after delay(); it lowers smoothed too. Without a usable local (NaN) nothing changes.
inline double capped(double d, double& smoothed, uint32_t count, const uint32_t* delays, const uint32_t* ticks, uint32_t available,
                     double local)
{
    if (count < 2 || !std::isfinite(local) || !std::isfinite(d)) return d;
    for (uint32_t i = 0; i < available; i++)
        if (delays[i] < kKeepalive) {
            const double bound = local - double(ticks[i]) + double(delays[i]) + kCapSlack;
            if (bound >= 1.0 && d > bound) {
                double fall = (d - bound) * kFastShare;
                fall = fall < kDown ? kDown : fall > kFastMax ? kFastMax : fall;
                d = d - fall > bound ? d - fall : bound;
                smoothed = d;
            }
            return d;
        }
    return d;
}

constexpr double kRampAccel = 0.05, kRampReset = 20.0;
struct Ramp {
    double local = NAN, value = NAN, move = 0.0;
};
// d: the delay the rules give now (after delay() and capped()); local: the tick drawn at. Returns the delay to use (the
// caller stores it as the body's eased delay too).
inline double ramp(Ramp& r, double d, double local)
{
    if (!std::isfinite(local) || !usable(d) || !usable(r.value) || !std::isfinite(r.local) || local < r.local ||
        local - r.local > 30.0 || std::fabs(d - r.value) > kRampReset) {
        r.local = local, r.value = d, r.move = 0.0;
        return d;
    }
    const double ticks = local - r.local;
    if (ticks <= 0.0) return r.value;
    const double want = (d - r.value) / ticks; // per tick
    const double a = kRampAccel * ticks;
    double move = want;
    if (move < r.move - a) move = r.move - a;
    if (move > r.move + a) move = r.move + a;
    r.move = move;
    r.value += move * ticks;
    r.local = local;
    return r.value;
}

// The game's own, for comparison in tests: eased toward the newest pose's value whatever it is.
inline double game_delay(uint32_t count, const uint32_t* delays, double& smoothed)
{
    if (count == 0) return 1.0;
    if (count == 1) return double(delays[0]);
    smoothed = (double(delays[0]) - smoothed) * double(0.0010000000474974513) + smoothed;
    return smoothed;
}

} // namespace stream_delay
