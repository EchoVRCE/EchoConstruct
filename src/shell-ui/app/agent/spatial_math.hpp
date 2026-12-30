#pragma once
// Small vector, quaternion and box helpers for the agent's spatial code. Conventions (MCP_DESIGN 11.1): Y up,
// metres, yaw 0 looks down +Z and positive yaw turns toward +X.
#include <algorithm>
#include <cmath>
#include <optional>

#include <echo_contracts.hpp>

namespace echo::agent {

inline constexpr f32 kPi = 3.14159265358979f;
inline constexpr f32 kDegToRad = kPi / 180.f;

inline Vec3 operator+(Vec3 a, Vec3 b) noexcept { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
inline Vec3 operator-(Vec3 a, Vec3 b) noexcept { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
inline Vec3 operator*(Vec3 a, f32 s) noexcept { return {a.x * s, a.y * s, a.z * s}; }
inline f32  dot(Vec3 a, Vec3 b) noexcept { return a.x * b.x + a.y * b.y + a.z * b.z; }
inline Vec3 cross(Vec3 a, Vec3 b) noexcept { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
inline f32  length(Vec3 a) noexcept { return std::sqrt(dot(a, a)); }
inline Vec3 normalized(Vec3 a) noexcept {
    const f32 l = length(a);
    return l > 0.f ? a * (1.f / l) : Vec3{};
}
inline f32 axis_of(Vec3 v, int axis) noexcept { return axis == 0 ? v.x : axis == 1 ? v.y : v.z; }
inline f32& axis_ref(Vec3& v, int axis) noexcept { return axis == 0 ? v.x : axis == 1 ? v.y : v.z; }

inline Quat quat_mul(Quat a, Quat b) noexcept {
    return {a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y, a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
            a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w, a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z};
}
inline Vec3 quat_rotate(Quat q, Vec3 v) noexcept {
    const Vec3 u{q.x, q.y, q.z};
    const Vec3 t = cross(u, v) * 2.f;
    return v + t * q.w + cross(u, t);
}
inline Quat quat_from_yaw_deg(f32 yaw) noexcept {
    const f32 h = yaw * kDegToRad * 0.5f;
    return {0.f, std::sin(h), 0.f, std::cos(h)};
}
// The heading of the rotated +Z, in degrees in (-180, 180].
inline f32 yaw_deg_of(Quat q) noexcept {
    const Vec3 f = quat_rotate(q, {0.f, 0.f, 1.f});
    if (std::fabs(f.x) < 1e-6f && std::fabs(f.z) < 1e-6f) return 0.f;
    return std::atan2(f.x, f.z) / kDegToRad;
}
inline f32 yaw_deg_toward(Vec3 from, Vec3 to) noexcept {
    const Vec3 d = to - from;
    if (std::fabs(d.x) < 1e-6f && std::fabs(d.z) < 1e-6f) return 0.f;
    return std::atan2(d.x, d.z) / kDegToRad;
}

// Row-major 3x3 rotation or reflection matrix.
struct Mat3 {
    f32 m[3][3]{{1, 0, 0}, {0, 1, 0}, {0, 0, 1}};
};
inline Mat3 mat3_mul(const Mat3& a, const Mat3& b) noexcept {
    Mat3 r;
    for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 3; ++j) r.m[i][j] = a.m[i][0] * b.m[0][j] + a.m[i][1] * b.m[1][j] + a.m[i][2] * b.m[2][j];
    return r;
}
inline Vec3 mat3_apply(const Mat3& a, Vec3 v) noexcept {
    return {a.m[0][0] * v.x + a.m[0][1] * v.y + a.m[0][2] * v.z, a.m[1][0] * v.x + a.m[1][1] * v.y + a.m[1][2] * v.z,
            a.m[2][0] * v.x + a.m[2][1] * v.y + a.m[2][2] * v.z};
}
inline Mat3 mat3_of(Quat q) noexcept {
    Mat3 r;
    const Vec3 x = quat_rotate(q, {1, 0, 0}), y = quat_rotate(q, {0, 1, 0}), z = quat_rotate(q, {0, 0, 1});
    for (int i = 0; i < 3; ++i) r.m[i][0] = axis_of(x, i), r.m[i][1] = axis_of(y, i), r.m[i][2] = axis_of(z, i);
    return r;
}
// The quaternion of a proper rotation matrix (det +1).
inline Quat quat_of(const Mat3& a) noexcept {
    const f32 tr = a.m[0][0] + a.m[1][1] + a.m[2][2];
    Quat q;
    if (tr > 0.f) {
        const f32 s = std::sqrt(tr + 1.f) * 2.f;
        q = {(a.m[2][1] - a.m[1][2]) / s, (a.m[0][2] - a.m[2][0]) / s, (a.m[1][0] - a.m[0][1]) / s, 0.25f * s};
    } else if (a.m[0][0] > a.m[1][1] && a.m[0][0] > a.m[2][2]) {
        const f32 s = std::sqrt(1.f + a.m[0][0] - a.m[1][1] - a.m[2][2]) * 2.f;
        q = {0.25f * s, (a.m[0][1] + a.m[1][0]) / s, (a.m[0][2] + a.m[2][0]) / s, (a.m[2][1] - a.m[1][2]) / s};
    } else if (a.m[1][1] > a.m[2][2]) {
        const f32 s = std::sqrt(1.f + a.m[1][1] - a.m[0][0] - a.m[2][2]) * 2.f;
        q = {(a.m[0][1] + a.m[1][0]) / s, 0.25f * s, (a.m[1][2] + a.m[2][1]) / s, (a.m[0][2] - a.m[2][0]) / s};
    } else {
        const f32 s = std::sqrt(1.f + a.m[2][2] - a.m[0][0] - a.m[1][1]) * 2.f;
        q = {(a.m[0][2] + a.m[2][0]) / s, (a.m[1][2] + a.m[2][1]) / s, 0.25f * s, (a.m[1][0] - a.m[0][1]) / s};
    }
    const f32 n = std::sqrt(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w);
    return {q.x / n, q.y / n, q.z / n, q.w / n};
}

inline Vec3 center_of(const Aabb& b) noexcept { return (b.lo + b.hi) * 0.5f; }
inline Vec3 half_of(const Aabb& b) noexcept { return (b.hi - b.lo) * 0.5f; }
inline Aabb box_around(Vec3 c, Vec3 half) noexcept { return {c - half, c + half}; }
inline Aabb merged(const Aabb& a, const Aabb& b) noexcept {
    return {{std::min(a.lo.x, b.lo.x), std::min(a.lo.y, b.lo.y), std::min(a.lo.z, b.lo.z)},
            {std::max(a.hi.x, b.hi.x), std::max(a.hi.y, b.hi.y), std::max(a.hi.z, b.hi.z)}};
}
inline bool overlaps(const Aabb& a, const Aabb& b) noexcept {
    return a.lo.x <= b.hi.x && b.lo.x <= a.hi.x && a.lo.y <= b.hi.y && b.lo.y <= a.hi.y && a.lo.z <= b.hi.z && b.lo.z <= a.hi.z;
}
inline bool contains(const Aabb& b, Vec3 p) noexcept {
    return p.x >= b.lo.x && p.x <= b.hi.x && p.y >= b.lo.y && p.y <= b.hi.y && p.z >= b.lo.z && p.z <= b.hi.z;
}
inline f32 distance_sq_to(const Aabb& b, Vec3 p) noexcept {
    const f32 dx = std::max({b.lo.x - p.x, 0.f, p.x - b.hi.x});
    const f32 dy = std::max({b.lo.y - p.y, 0.f, p.y - b.hi.y});
    const f32 dz = std::max({b.lo.z - p.z, 0.f, p.z - b.hi.z});
    return dx * dx + dy * dy + dz * dz;
}
// Depth by which two boxes interpenetrate along their least-overlapping axis; <= 0 when apart.
inline f32 penetration(const Aabb& a, const Aabb& b) noexcept {
    const f32 px = std::min(a.hi.x, b.hi.x) - std::max(a.lo.x, b.lo.x);
    const f32 py = std::min(a.hi.y, b.hi.y) - std::max(a.lo.y, b.lo.y);
    const f32 pz = std::min(a.hi.z, b.hi.z) - std::max(a.lo.z, b.lo.z);
    return std::min({px, py, pz});
}

inline bool g_mutant_ray_inside = false;   // must-fail: a box around the origin is hit at t = 0
struct BoxHit {
    f32  t{};
    Vec3 normal{};   // the face entered; zero when the ray starts inside
    bool entered() const noexcept { return g_mutant_ray_inside || normal.x != 0.f || normal.y != 0.f || normal.z != 0.f; }
};
// Slab test of the ray origin + t * dir for t in [0, t_max]. `inv_dir` is 1/dir per axis (inf for a zero axis).
inline std::optional<BoxHit> ray_box(Vec3 origin, Vec3 inv_dir, const Aabb& b, f32 t_max) noexcept {
    f32  t0 = 0.f, t1 = t_max;
    int  entered = -1;
    bool negative = false;
    for (int axis = 0; axis < 3; ++axis) {
        const f32 o = axis_of(origin, axis), inv = axis_of(inv_dir, axis);
        const f32 lo = axis_of(b.lo, axis), hi = axis_of(b.hi, axis);
        if (std::isinf(inv)) {
            if (o < lo || o > hi) return std::nullopt;
            continue;
        }
        f32 near_t = (lo - o) * inv, far_t = (hi - o) * inv;
        const bool flipped = near_t > far_t;
        if (flipped) std::swap(near_t, far_t);
        if (near_t > t0) t0 = near_t, entered = axis, negative = !flipped;
        t1 = std::min(t1, far_t);
        if (t0 > t1) return std::nullopt;
    }
    BoxHit hit{t0, {}};
    if (entered >= 0) axis_ref(hit.normal, entered) = negative ? -1.f : 1.f;
    return hit;
}
inline Vec3 inverse_dir(Vec3 d) noexcept {
    const auto inv = [](f32 v) { return v == 0.f ? INFINITY : 1.f / v; };
    return {inv(d.x), inv(d.y), inv(d.z)};
}

}  // namespace echo::agent
