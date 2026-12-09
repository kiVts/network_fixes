#pragma once

#include <cmath>
#include <cstring>

namespace ride {

struct Pose {
    double R[3][3];
    double p[3];
};

struct Twist {
    double w[3]; // rotation vector per tick (body frame)
    double v[3]; // translation part per tick (body frame, exponential coordinates)
};

inline Pose pose_from(const double* m)
{
    Pose a;
    for (int r = 0; r < 3; r++)
        for (int c = 0; c < 3; c++) a.R[r][c] = m[c * 4 + r];
    for (int k = 0; k < 3; k++) a.p[k] = m[12 + k];
    return a;
}

// Writes a into m, keeping m's other elements (3, 7, 11, 15).
inline void pose_to(const Pose& a, double* m)
{
    for (int r = 0; r < 3; r++)
        for (int c = 0; c < 3; c++) m[c * 4 + r] = a.R[r][c];
    for (int k = 0; k < 3; k++) m[12 + k] = a.p[k];
}

inline void mul3(const double A[3][3], const double B[3][3], double C[3][3])
{
    double t[3][3];
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++) t[i][j] = A[i][0] * B[0][j] + A[i][1] * B[1][j] + A[i][2] * B[2][j];
    memcpy(C, t, sizeof(t));
}

inline void mulv(const double A[3][3], const double x[3], double y[3])
{
    double t[3];
    for (int i = 0; i < 3; i++) t[i] = A[i][0] * x[0] + A[i][1] * x[1] + A[i][2] * x[2];
    memcpy(y, t, sizeof(t));
}

inline void transpose3(const double A[3][3], double B[3][3])
{
    double t[3][3];
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++) t[i][j] = A[j][i];
    memcpy(B, t, sizeof(t));
}

// [w]x and [w]x^2
inline void skew(const double w[3], double K[3][3])
{
    K[0][0] = 0;     K[0][1] = -w[2]; K[0][2] = w[1];
    K[1][0] = w[2];  K[1][1] = 0;     K[1][2] = -w[0];
    K[2][0] = -w[1]; K[2][1] = w[0];  K[2][2] = 0;
}

// a I + b K + c K^2
inline void combo(double a, double b, double c, const double w[3], double M[3][3])
{
    double K[3][3], K2[3][3];
    skew(w, K);
    mul3(K, K, K2);
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++) M[i][j] = (i == j ? a : 0.0) + b * K[i][j] + c * K2[i][j];
}

inline double norm3(const double w[3]) { return std::sqrt(w[0] * w[0] + w[1] * w[1] + w[2] * w[2]); }

// A finite, orthonormal, right-handed transform (what a rigid body pose is).
inline bool is_rigid(const double* m)
{
    for (int i = 0; i < 16; i++)
        if (!std::isfinite(m[i])) return false;
    if (std::fabs(m[3]) > 1e-9 || std::fabs(m[7]) > 1e-9 || std::fabs(m[11]) > 1e-9 || std::fabs(m[15] - 1.0) > 1e-9) return false;
    Pose a = pose_from(m);
    double Rt[3][3], I[3][3];
    transpose3(a.R, Rt);
    mul3(Rt, a.R, I);
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++)
            if (std::fabs(I[i][j] - (i == j ? 1.0 : 0.0)) > 1e-3) return false;
    double det = a.R[0][0] * (a.R[1][1] * a.R[2][2] - a.R[1][2] * a.R[2][1]) -
                 a.R[0][1] * (a.R[1][0] * a.R[2][2] - a.R[1][2] * a.R[2][0]) +
                 a.R[0][2] * (a.R[1][0] * a.R[2][1] - a.R[1][1] * a.R[2][0]);
    return det > 0.5;
}

// Rotation vector of R (shortest way). False when the angle is too close to half a turn to have a reliable axis.
inline bool rot_log(const double R[3][3], double w[3])
{
    double s[3] = {(R[2][1] - R[1][2]) * 0.5, (R[0][2] - R[2][0]) * 0.5, (R[1][0] - R[0][1]) * 0.5};
    double c = (R[0][0] + R[1][1] + R[2][2] - 1.0) * 0.5;
    c = c > 1 ? 1 : c < -1 ? -1 : c;
    double sn = norm3(s);
    double th = std::atan2(sn, c);
    if (th > 3.0) return false;
    if (sn < 1e-12) {
        w[0] = w[1] = w[2] = 0;
        return true;
    }
    for (int k = 0; k < 3; k++) w[k] = s[k] / sn * th;
    return true;
}

inline void rot_exp(const double w[3], double R[3][3])
{
    double th = norm3(w);
    if (th < 1e-9) {
        combo(1.0, 1.0, 0.5, w, R);
        return;
    }
    combo(1.0, std::sin(th) / th, (1.0 - std::cos(th)) / (th * th), w, R);
}

// SE(3): p = V(w) v
inline void se3_V(const double w[3], double V[3][3])
{
    double th = norm3(w);
    if (th < 1e-6) {
        combo(1.0, 0.5, 1.0 / 6.0, w, V);
        return;
    }
    double t2 = th * th;
    combo(1.0, (1.0 - std::cos(th)) / t2, (th - std::sin(th)) / (t2 * th), w, V);
}

inline void se3_Vinv(const double w[3], double Vi[3][3])
{
    double th = norm3(w);
    if (th < 1e-6) {
        combo(1.0, -0.5, 1.0 / 12.0, w, Vi);
        return;
    }
    double t2 = th * th;
    combo(1.0, -0.5, (1.0 - th * std::sin(th) / (2.0 * (1.0 - std::cos(th)))) / t2, w, Vi);
}

// The constant body-frame twist that takes pose a to pose b in `ticks` (> 0).
inline bool twist_between(const double* ma, const double* mb, double ticks, Twist& out)
{
    if (!(ticks > 0) || !is_rigid(ma) || !is_rigid(mb)) return false;
    Pose a = pose_from(ma), b = pose_from(mb);
    double Rat[3][3], Rd[3][3], dp[3], pd[3], w[3], Vi[3][3], v[3];
    transpose3(a.R, Rat);
    mul3(Rat, b.R, Rd);
    for (int k = 0; k < 3; k++) dp[k] = b.p[k] - a.p[k];
    mulv(Rat, dp, pd);
    if (!rot_log(Rd, w)) return false;
    se3_Vinv(w, Vi);
    mulv(Vi, pd, v);
    for (int k = 0; k < 3; k++) {
        out.w[k] = w[k] / ticks;
        out.v[k] = v[k] / ticks;
    }
    return true;
}

// m * exp(ticks * xi) into out (out may be m). m's elements 3, 7, 11, 15 are kept.
inline void extrapolate(const double* m, const Twist& tw, double ticks, double* out)
{
    Pose b = pose_from(m);
    double w[3], v[3], R[3][3], V[3][3], p[3], q[3];
    for (int k = 0; k < 3; k++) {
        w[k] = tw.w[k] * ticks;
        v[k] = tw.v[k] * ticks;
    }
    rot_exp(w, R);
    se3_V(w, V);
    mulv(V, v, p);
    Pose r;
    mul3(b.R, R, r.R);
    mulv(b.R, p, q);
    for (int k = 0; k < 3; k++) r.p[k] = b.p[k] + q[k];
    if (out != m) memcpy(out, m, 16 * sizeof(double));
    pose_to(r, out);
}

// a * b into out (out may be a or b); elements 3, 7, 11, 15 are b's.
inline void compose(const double* ma, const double* mb, double* out)
{
    Pose a = pose_from(ma), b = pose_from(mb), r;
    mul3(a.R, b.R, r.R);
    mulv(a.R, b.p, r.p);
    for (int k = 0; k < 3; k++) r.p[k] += a.p[k];
    double t[16];
    memcpy(t, mb, sizeof t);
    pose_to(r, t);
    memcpy(out, t, sizeof t);
}

// The inverse of a rigid transform into out (out may be m); elements 3, 7, 11, 15 are m's.
inline void inverse(const double* m, double* out)
{
    Pose a = pose_from(m), r;
    transpose3(a.R, r.R);
    mulv(r.R, a.p, r.p);
    for (int k = 0; k < 3; k++) r.p[k] = -r.p[k];
    double t[16];
    memcpy(t, m, sizeof t);
    pose_to(r, t);
    memcpy(out, t, sizeof t);
}

// How fast the twist moves the body's origin (m per tick) and turns it (rad per tick), for sanity limits.
inline double twist_speed(const Twist& tw)
{
    double V[3][3], p[3];
    se3_V(tw.w, V);
    mulv(V, tw.v, p);
    return norm3(p);
}
inline double twist_turn(const Twist& tw) { return norm3(tw.w); }

} // namespace ride
