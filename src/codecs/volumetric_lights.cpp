#include <echo/codecs/volumetric_lights.hpp>

#include <algorithm>
#include <cmath>
#include <cstring>

namespace echo::codecs {
namespace {

Vec3 add(Vec3 a, Vec3 b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
Vec3 sub(Vec3 a, Vec3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
Vec3 mul(Vec3 a, f32 k) { return {a.x * k, a.y * k, a.z * k}; }
Vec3 mul(Vec3 a, Vec3 b) { return {a.x * b.x, a.y * b.y, a.z * b.z}; }
f32  dot(Vec3 a, Vec3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
Vec3 cross(Vec3 a, Vec3 b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }

Vec3 normalized(Vec3 v, Vec3 fallback) {
    const f32 len = std::sqrt(dot(v, v));
    return len > 1e-6f ? mul(v, 1.f / len) : fallback;
}

Vec3 rotate(const Quat& q, Vec3 v) {
    const Vec3 u{q.x, q.y, q.z};
    const Vec3 t = mul(cross(u, v), 2.f);
    return add(add(v, mul(t, q.w)), cross(u, t));
}

Quat conjugate(const Quat& q) { return {-q.x, -q.y, -q.z, q.w}; }

Vec3 safe_inverse(Vec3 s) {
    const auto inv = [](f32 k) { return std::abs(k) > 1e-8f ? 1.f / k : 0.f; };
    return {inv(s.x), inv(s.y), inv(s.z)};
}

// Rotation whose columns are the orthonormal axes x, y, z.
Quat quat_of_basis(Vec3 x, Vec3 y, Vec3 z) {
    const f32 trace = x.x + y.y + z.z;
    Quat q;
    if (trace > 0.f) {
        const f32 s = std::sqrt(trace + 1.f) * 2.f;
        q = {(y.z - z.y) / s, (z.x - x.z) / s, (x.y - y.x) / s, 0.25f * s};
    } else if (x.x > y.y && x.x > z.z) {
        const f32 s = std::sqrt(1.f + x.x - y.y - z.z) * 2.f;
        q = {0.25f * s, (y.x + x.y) / s, (z.x + x.z) / s, (y.z - z.y) / s};
    } else if (y.y > z.z) {
        const f32 s = std::sqrt(1.f + y.y - x.x - z.z) * 2.f;
        q = {(y.x + x.y) / s, 0.25f * s, (z.y + y.z) / s, (z.x - x.z) / s};
    } else {
        const f32 s = std::sqrt(1.f + z.z - x.x - y.y) * 2.f;
        q = {(z.x + x.z) / s, (z.y + y.z) / s, 0.25f * s, (x.y - y.x) / s};
    }
    const f32 len = std::sqrt(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w);
    return len > 0.f ? Quat{q.x / len, q.y / len, q.z / len, q.w / len} : Quat{};
}

}  // namespace

VolumetricLight volumetric_light_of(const SceneRecord<296>& row) {
    VolumetricLight v;
    std::memcpy(&v, row.data(), sizeof v);
    return v;
}

SceneRecord<296> volumetric_row_of(const VolumetricLight& v) {
    SceneRecord<296> row;
    std::memcpy(row.data(), &v, sizeof v);
    return row;
}

std::vector<VolumetricLight> volumetric_lights_of(std::span<const SceneRecord<296>> rows) {
    std::vector<VolumetricLight> out;
    out.reserve(rows.size());
    for (const SceneRecord<296>& row : rows) out.push_back(volumetric_light_of(row));
    return out;
}

Aabb volume_bounds(const VolumetricLight& v) {
    Aabb box{v.verts[0], v.verts[0]};
    for (const Vec3& p : v.verts) {
        box.lo = {std::min(box.lo.x, p.x), std::min(box.lo.y, p.y), std::min(box.lo.z, p.z)};
        box.hi = {std::max(box.hi.x, p.x), std::max(box.hi.y, p.y), std::max(box.hi.z, p.z)};
    }
    return box;
}

Trs volume_frame(const VolumetricLight& v) {
    Vec3 centre{};
    for (const Vec3& p : v.verts) centre = add(centre, p);
    const Vec3 x = normalized(v.right, {1.f, 0.f, 0.f});
    Vec3 z = sub(v.forward, mul(x, dot(v.forward, x)));
    z = normalized(z, std::abs(x.z) < 0.9f ? normalized(cross(x, {0.f, 0.f, 1.f}), {0.f, 1.f, 0.f}) : Vec3{0.f, 1.f, 0.f});
    z = normalized(sub(z, mul(x, dot(z, x))), {0.f, 0.f, 1.f});
    const Vec3 y = cross(z, x);
    Trs frame;
    frame.pos = mul(centre, 1.f / 8.f);
    frame.rot = quat_of_basis(x, y, z);
    return frame;
}

VolumetricLight volume_moved(const VolumetricLight& v, const Trs& from, const Trs& to) {
    const Vec3 unscale = safe_inverse(from.scale);
    const Quat back = conjugate(from.rot);
    const auto linear = [&](Vec3 d) { return rotate(to.rot, mul(mul(rotate(back, d), unscale), to.scale)); };
    const auto point = [&](Vec3 p) { return add(to.pos, linear(sub(p, from.pos))); };
    VolumetricLight out = v;
    out.position = point(v.position);
    for (Vec3& p : out.verts) p = point(p);
    out.forward = linear(v.forward);
    out.right = linear(v.right);
    out.left = linear(v.left);
    return out;
}

VolumetricLight default_volumetric_light(Vec3 centre, u64 name) {
    constexpr f32 kHalf = 1.f;
    VolumetricLight v;
    v.name = name;
    v.colour = {1.f, 1.f, 1.f};
    v.intensity = 2.f;
    v.forward = {0.f, 0.f, 2.f * kHalf};
    v.right = {kHalf, 0.f, 0.f};
    v.left = {0.f, kHalf, 0.f};
    v.position = {centre.x, centre.y, centre.z - kHalf};
    const Vec3 quad[4] = {{kHalf, kHalf, 0.f}, {kHalf, -kHalf, 0.f}, {-kHalf, -kHalf, 0.f}, {-kHalf, kHalf, 0.f}};
    for (int i = 0; i < 4; ++i) {
        v.verts[i] = add(v.position, quad[i]);
        v.verts[i + 4] = add(v.verts[i], v.forward);
    }
    v.far_offset = 0.43f;
    v.near_offset = 0.02f;
    v.radius_offset = 1.f;
    v.left_slope = 0.096f;
    v.right_slope = 0.663f;
    v.slices = 4.f;
    v.atten_factor = 1.f;
    v.proximity_end = 1.f;
    v.proximity_start = 5.f;
    v.distant_start = 20.f;
    v.distant_end = 30.f;
    v.joint_offset_index = 0xFFFFFFFFu;
    v.parent_joint = ~u64{0};
    return v;
}

}  // namespace echo::codecs
