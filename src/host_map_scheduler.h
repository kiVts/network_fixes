#pragma once
#include <algorithm>
#include <cmath>

namespace host_map {
inline constexpr int default_budget_ms = 32;
inline constexpr int default_min_fps = 15;
class Scheduler {
    double previous_ = -1, credit_ms_ = 0, period_ = 16;
    double screen_ms_ = 0, last_sim_ms_ = 0;
public:
    static constexpr int max_ticks = 6;
    void reset() { previous_ = -1; credit_ms_ = 0; screen_ms_ = 0; last_sim_ms_ = 0; }
    void frame(double now, double period) {
        period_ = std::clamp(period, 1.0, 1000.0);
        if (previous_ < 0 || now < previous_) credit_ms_ = period_;
        else {
            const double interval = now - previous_;
            credit_ms_ += std::min(interval, 250.0);
            // What the screen took last frame (a long one, a load, counts as at most 250 ms).
            const double screen = std::clamp(std::min(interval, 250.0) - last_sim_ms_, 0.0, 250.0);
            screen_ms_ = screen_ms_ > 0 ? 0.8 * screen_ms_ + 0.2 * screen : screen;
        }
        previous_ = now;
        last_sim_ms_ = 0;
        credit_ms_ = std::min(credit_ms_, max_ticks * period_);
    }
    // The frame's simulation time so far (the caller adds each call's).
    void simulated(double ms) { last_sim_ms_ += std::max(0.0, ms); }
    double screen_ms() const { return screen_ms_; }
    // Simulation time this frame may take: base, or more while the screen's own cost leaves room under 1000 / min_fps.
    double budget(double base, int min_fps) const {
        if (min_fps <= 0) return base;
        const double frame = 1000.0 / min_fps;
        return std::max(base, frame - screen_ms_);
    }
    bool due() const { return credit_ms_ + 1e-6 >= period_; }
    void consumed() { credit_ms_ = std::max(0.0, credit_ms_ - period_); }
};
}
