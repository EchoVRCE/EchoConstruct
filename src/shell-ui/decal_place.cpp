#include <ui/decal_place.hpp>

#include <cmath>

namespace echo::ui {
namespace {

bool g_ignores_normal = false;

Vec3 add(Vec3 a, Vec3 b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
Vec3 scaled(Vec3 v, f32 k) { return {v.x * k, v.y * k, v.z * k}; }
f32  dot(Vec3 a, Vec3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
Vec3 cross(Vec3 a, Vec3 b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
f32  length(Vec3 v) { return std::sqrt(dot(v, v)); }

// `v` with its part along the unit `n` removed, normalised; zero when `v` runs (nearly) along `n`.
Vec3 on_plane(Vec3 v, Vec3 n) {
    const Vec3 flat = add(v, scaled(n, -dot(v, n)));
    const f32  len = length(flat);
    return len > 0.05f ? scaled(flat, 1.f / len) : Vec3{};
}

// Columns x, y, z are the local axes in world space.
Quat quat_from_axes(Vec3 x, Vec3 y, Vec3 z) {
    const f32 trace = x.x + y.y + z.z;
    if (trace > 0.f) {
        const f32 s = std::sqrt(trace + 1.f) * 2.f;
        return {(y.z - z.y) / s, (z.x - x.z) / s, (x.y - y.x) / s, 0.25f * s};
    }
    if (x.x > y.y && x.x > z.z) {
        const f32 s = std::sqrt(1.f + x.x - y.y - z.z) * 2.f;
        return {0.25f * s, (y.x + x.y) / s, (z.x + x.z) / s, (y.z - z.y) / s};
    }
    if (y.y > z.z) {
        const f32 s = std::sqrt(1.f + y.y - x.x - z.z) * 2.f;
        return {(y.x + x.y) / s, 0.25f * s, (z.y + y.z) / s, (z.x - x.z) / s};
    }
    const f32 s = std::sqrt(1.f + z.z - x.x - y.y) * 2.f;
    return {(z.x + x.z) / s, (z.y + y.z) / s, 0.25f * s, (x.y - y.x) / s};
}

}  // namespace

Vec3 surface_normal(const std::array<Vec3, 3>& corners, Vec3 eye) {
    const Vec3 to_first = scaled(corners[0], -1.f);
    const Vec3 n = cross(add(corners[1], to_first), add(corners[2], to_first));
    const f32  len = length(n);
    if (len < 1e-12f) return {};
    return scaled(n, (dot(n, add(eye, to_first)) < 0.f ? -1.f : 1.f) / len);
}

void set_decal_ignores_normal(bool on) { g_ignores_normal = on; }

DecalPlacement decal_placement(Vec3 point, Vec3 normal, Vec3 camera_up, Vec3 camera_forward) {
    const f32 len = length(normal);
    const Vec3 n = g_ignores_normal || len < 1e-6f ? Vec3{0.f, 1.f, 0.f} : scaled(normal, 1.f / len);
    Vec3 up = on_plane(camera_up, n);
    if (length(up) == 0.f) up = on_plane(camera_forward, n);
    if (length(up) == 0.f) up = on_plane(std::fabs(n.x) < 0.9f ? Vec3{1.f, 0.f, 0.f} : Vec3{0.f, 0.f, 1.f}, n);
    const Vec3 z = scaled(n, -1.f);
    const Vec3 x = cross(up, z);
    return {add(point, scaled(n, kDecalSurfaceOffset)), quat_from_axes(x, up, z)};
}

}  // namespace echo::ui
