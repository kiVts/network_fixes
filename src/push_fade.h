#pragma once
#include <cmath>
#include <cstdint>

namespace push_fade {

constexpr uint32_t kTicks = 100; // the game's own: weight 1 - 0.01 per tick of sample time

struct Correction {
    double axis[3] = {0, 0, 1}; // unit rotation axis of the correction (any when angle is 0)
    double angle = 0;           // radians, 0..pi
    double dp[3] = {};          // local position - sample position
};

inline double at(const double* t, int r, int c) { return t[c * 4 + r]; }

// The correction that turns the sample into the local pose: local.R = D * sample.R, local.p = sample.p + dp. False when
// either transform isn't finite or a rotation, or it is larger than max_m / max_rad (then a fade would sweep the body
// through whatever lies between: a jump is safer). max_rad below 3 (the axis is lost near half a turn).
inline bool correction(const double local[16], const double sample[16], double max_m, double max_rad, Correction& out)
{
    for (int i = 0; i < 16; i++)
        if (!std::isfinite(local[i]) || !std::isfinite(sample[i])) return false;
    const double* both[2] = {local, sample};
    for (const double* t : both)
        for (int c = 0; c < 3; c++) {
            double n = at(t, 0, c) * at(t, 0, c) + at(t, 1, c) * at(t, 1, c) + at(t, 2, c) * at(t, 2, c);
            if (std::fabs(n - 1) > 1e-3) return false;
        }
    double d[3][3];
    for (int r = 0; r < 3; r++)
        for (int c = 0; c < 3; c++) {
            d[r][c] = 0;
            for (int k = 0; k < 3; k++) d[r][c] += at(local, r, k) * at(sample, c, k); // L * S^T
        }
    double tr = d[0][0] + d[1][1] + d[2][2];
    double cosine = std::fmax(-1.0, std::fmin(1.0, (tr - 1) / 2));
    double angle = std::acos(cosine);
    double ax[3] = {d[2][1] - d[1][2], d[0][2] - d[2][0], d[1][0] - d[0][1]};
    double s = std::sqrt(ax[0] * ax[0] + ax[1] * ax[1] + ax[2] * ax[2]); // 2 sin(angle): the axis is lost near half a turn
    if (angle > 3.0) return false;
    Correction c;
    if (angle > 1e-9 && s > 1e-12)
        for (int k = 0; k < 3; k++) c.axis[k] = ax[k] / s;
    else
        angle = 0;
    c.angle = angle;
    for (int k = 0; k < 3; k++) c.dp[k] = local[12 + k] - sample[12 + k];
    double m = std::sqrt(c.dp[0] * c.dp[0] + c.dp[1] * c.dp[1] + c.dp[2] * c.dp[2]);
    if (!(m <= max_m) || !(angle <= max_rad)) return false;
    out = c;
    return true;
}

// How much of the correction is left after `ticks` (1 at the handoff, 0 from kTicks on), linear like the game's.
inline double remaining(uint32_t ticks) { return ticks >= kTicks ? 0.0 : 1.0 - double(ticks) / kTicks; }

// The sample with `left` (0..1) of the correction: rotation by left x angle about the axis, then the position offset.
inline void apply(const Correction& c, const double sample[16], double left, double out[16])
{
    left = std::fmax(0.0, std::fmin(1.0, left));
    for (int i = 0; i < 16; i++) out[i] = sample[i];
    double a = c.angle * left, co = std::cos(a), si = std::sin(a), x = c.axis[0], y = c.axis[1], z = c.axis[2];
    double r[3][3] = {{co + x * x * (1 - co), x * y * (1 - co) - z * si, x * z * (1 - co) + y * si},
                      {y * x * (1 - co) + z * si, co + y * y * (1 - co), y * z * (1 - co) - x * si},
                      {z * x * (1 - co) - y * si, z * y * (1 - co) + x * si, co + z * z * (1 - co)}};
    for (int row = 0; row < 3; row++)
        for (int col = 0; col < 3; col++) {
            double v = 0;
            for (int k = 0; k < 3; k++) v += r[row][k] * at(sample, k, col);
            out[col * 4 + row] = v;
        }
    for (int k = 0; k < 3; k++) out[12 + k] = sample[12 + k] + c.dp[k] * left;
}

} // namespace push_fade
