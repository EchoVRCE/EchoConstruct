#pragma once
// Turned boxes in double precision, for the visibility planner.
#include <cmath>

#include <echo/codecs/visibility_resource.hpp>
#include <echo_contracts.hpp>

namespace echo::visbuild {

struct D3 { double x, y, z; };
inline D3 operator+(D3 a, D3 b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
inline D3 operator-(D3 a, D3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
inline D3 operator*(D3 a, double s) { return {a.x * s, a.y * s, a.z * s}; }
inline double dot(D3 a, D3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
inline D3 cross(D3 a, D3 b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
inline D3 of(Vec3 v) { return {v.x, v.y, v.z}; }

struct Box {
    D3     c;
    D3     axis[3];
    double half[3];
    D3     extent;   // world AABB half extents
};

inline void set_extent(Box& b) {
    b.extent = {0, 0, 0};
    for (int i = 0; i < 3; ++i)
        b.extent = b.extent + D3{std::fabs(b.axis[i].x), std::fabs(b.axis[i].y), std::fabs(b.axis[i].z)} * b.half[i];
}

inline Box box_of(Vec3 centre, Quat q, Vec3 half) {
    const double n = std::sqrt(double(q.x) * q.x + double(q.y) * q.y + double(q.z) * q.z + double(q.w) * q.w);
    const D3 u{q.x / n, q.y / n, q.z / n};
    const double w = q.w / n;
    Box b{of(centre), {}, {half.x, half.y, half.z}, {}};
    const D3 unit[3] = {{1, 0, 0}, {0, 1, 0}, {0, 0, 1}};
    for (int i = 0; i < 3; ++i) {
        const D3 t = cross(u, unit[i]) * 2.0;
        b.axis[i] = unit[i] + t * w + cross(u, t);
    }
    set_extent(b);
    return b;
}
inline Box box_of(const codecs::VisibilityBox& v) { return box_of(v.centre, v.rotation, v.half); }
inline Box box_of(const Obb& o) { return box_of(o.pos, o.rot, o.half); }

inline bool aabbs_meet(const Box& a, const Box& b, double slack) {
    const D3 t = b.c - a.c;
    return std::fabs(t.x) <= a.extent.x + b.extent.x + slack && std::fabs(t.y) <= a.extent.y + b.extent.y + slack
           && std::fabs(t.z) <= a.extent.z + b.extent.z + slack;
}

// Separating-axis test over the 15 OBB axes; with no slack, touching counts as meeting.
inline bool boxes_meet(const Box& a, const Box& b, double slack) {
    if (!aabbs_meet(a, b, slack)) return false;
    const D3 t = b.c - a.c;
    const auto overlaps_on = [&](D3 axis) {
        const double len = std::sqrt(dot(axis, axis));
        if (len < 1e-9) return true;
        axis = axis * (1.0 / len);
        double ra = 0, rb = 0;
        for (int i = 0; i < 3; ++i) {
            ra += a.half[i] * std::fabs(dot(a.axis[i], axis));
            rb += b.half[i] * std::fabs(dot(b.axis[i], axis));
        }
        return std::fabs(dot(t, axis)) <= ra + rb + slack;
    };
    for (int i = 0; i < 3; ++i) {
        if (!overlaps_on(a.axis[i]) || !overlaps_on(b.axis[i])) return false;
    }
    for (int i = 0; i < 3; ++i) {
        for (int j = 0; j < 3; ++j) {
            if (!overlaps_on(cross(a.axis[i], b.axis[j]))) return false;
        }
    }
    return true;
}

inline bool contains(const Box& b, D3 p, double slack = 0) {
    const D3 d = p - b.c;
    for (int i = 0; i < 3; ++i) {
        if (std::fabs(dot(d, b.axis[i])) > b.half[i] + slack) return false;
    }
    return true;
}

inline bool contains(const Box& outer, const Box& inner, double slack) {
    for (int corner = 0; corner < 8; ++corner) {
        D3 q = inner.c;
        for (int k = 0; k < 3; ++k) q = q + inner.axis[k] * (corner >> k & 1 ? inner.half[k] : -inner.half[k]);
        if (!contains(outer, q, slack)) return false;
    }
    return true;
}

}  // namespace echo::visbuild
