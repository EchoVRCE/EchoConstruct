#include <ui/handle_math.hpp>

#include <algorithm>
#include <cmath>

namespace echo::ui::inspect {
namespace {

constexpr f32 kMinHalf = 0.01f;
constexpr f32 kParallel = 1e-6f;
constexpr f32 kPi = 3.14159265358979f;

bool g_priority_guard = true;

Vec3 add(Vec3 a, Vec3 b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
Vec3 sub(Vec3 a, Vec3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
Vec3 mul(Vec3 a, f32 s) { return {a.x * s, a.y * s, a.z * s}; }
f32  dot(Vec3 a, Vec3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
Vec3 cross(Vec3 a, Vec3 b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
f32  length(Vec3 a) { return std::sqrt(dot(a, a)); }
Vec3 unit_axis(u8 axis) { return {axis == 0 ? 1.f : 0.f, axis == 1 ? 1.f : 0.f, axis == 2 ? 1.f : 0.f}; }
f32& component(Vec3& v, u8 axis) { return axis == 0 ? v.x : axis == 1 ? v.y : v.z; }
f32  component(const Vec3& v, u8 axis) { return axis == 0 ? v.x : axis == 1 ? v.y : v.z; }
Quat conjugate(const Quat& q) { return {-q.x, -q.y, -q.z, q.w}; }
f32  safe_scale(f32 s) { return std::fabs(s) < 1e-6f ? 1.f : s; }

Quat normalized(const Quat& q) {
    const f32 n = std::sqrt(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w);
    if (n < 1e-12f) return {};
    return {q.x / n, q.y / n, q.z / n, q.w / n};
}

// Ray parameter where the ray enters a sphere of `radius` around `centre`, if it does.
std::optional<f32> hit_sphere(const Ray& ray, const Vec3& centre, f32 radius) {
    f32 along = 0.f;
    const f32 miss = ray_point_distance(ray, centre, &along);
    if (along < 0.f || miss > radius) return std::nullopt;
    return std::max(0.f, along - std::sqrt(radius * radius - miss * miss));
}

}  // namespace

Vec3 rotate(const Quat& q, const Vec3& v) {
    const Vec3 axis{q.x, q.y, q.z};
    const Vec3 t = mul(cross(axis, v), 2.f);
    return add(add(v, mul(t, q.w)), cross(axis, t));
}

Vec3 ring_point(const Vec3& centre, const Quat& basis, f32 radius, RingPlane plane, int segment, int segments) {
    const Vec3 u = rotate(basis, unit_axis(static_cast<u8>(plane.cos_axis)));
    const Vec3 v = rotate(basis, unit_axis(static_cast<u8>(plane.sin_axis)));
    const f32  a = 6.2831853f * static_cast<f32>(segment) / static_cast<f32>(segments);
    const f32  c = radius * std::cos(a), s = radius * std::sin(a);
    return {centre.x + u.x * c + v.x * s, centre.y + u.y * c + v.y * s, centre.z + u.z * c + v.z * s};
}

Quat quat_mul(const Quat& a, const Quat& b) {
    return {a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y,
            a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
            a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w,
            a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z};
}

Quat quat_axis_angle(const Vec3& unit_axis, f32 radians) {
    const f32 s = std::sin(radians * 0.5f);
    return {unit_axis.x * s, unit_axis.y * s, unit_axis.z * s, std::cos(radians * 0.5f)};
}

f32 snap(f32 value, f32 step) { return step > 0.f ? std::round(value / step) * step : value; }

f32 ray_point_distance(const Ray& ray, const Vec3& point, f32* along) {
    const Vec3 to = sub(point, ray.origin);
    const f32  t = dot(to, ray.dir);
    if (along != nullptr) *along = t;
    return length(sub(to, mul(ray.dir, t)));
}

Vec3 world_to_local(const Trs& frame, const Vec3& world) {
    const Vec3 v = rotate(conjugate(frame.rot), sub(world, frame.pos));
    return {v.x / safe_scale(frame.scale.x), v.y / safe_scale(frame.scale.y), v.z / safe_scale(frame.scale.z)};
}

Vec3 local_to_world(const Trs& frame, const Vec3& local) {
    return add(frame.pos, rotate(frame.rot, {local.x * frame.scale.x, local.y * frame.scale.y, local.z * frame.scale.z}));
}

Trs shifted(const Trs& at, const Vec3& by) {
    Trs out = at;
    out.pos = add(at.pos, rotate(at.rot, by));
    return out;
}

std::optional<Vec3> drag_plane_point(const Ray& ray, const Vec3& plane_point, const Vec3& plane_normal) {
    const f32 facing = dot(ray.dir, plane_normal);
    if (std::fabs(facing) < kParallel) return std::nullopt;
    const f32 t = dot(sub(plane_point, ray.origin), plane_normal) / facing;
    if (t < 0.f) return std::nullopt;
    return add(ray.origin, mul(ray.dir, t));
}

BoxHit hit_box(const Ray& ray, const Obb& box, f32 handle_radius, f32 ring_radius) {
    BoxHit best;
    const auto offer = [&](BoxPart part, u8 axis, bool negative, f32 distance) {
        if (best.part == BoxPart::None || distance < best.distance) best = {part, axis, negative, distance};
    };
    if (const auto t = hit_sphere(ray, box.pos, handle_radius)) offer(BoxPart::Centre, 0, false, *t);
    for (u8 axis = 0; axis < 3; ++axis) {
        const Vec3 dir = rotate(box.rot, unit_axis(axis));
        const f32  half = component(box.half, axis);
        if (half > 0.f) {
            for (const bool negative : {false, true}) {
                const Vec3 face = add(box.pos, mul(dir, negative ? -half : half));
                if (const auto t = hit_sphere(ray, face, handle_radius)) offer(BoxPart::Face, axis, negative, *t);
            }
        }
        if (const auto on_plane = drag_plane_point(ray, box.pos, dir)) {
            if (std::fabs(length(sub(*on_plane, box.pos)) - ring_radius) <= handle_radius) {
                offer(BoxPart::Ring, axis, false, length(sub(*on_plane, ray.origin)));
            }
        }
    }
    return best;
}

Obb box_world(const BoxValue& box, const Trs& frame) {
    return {local_to_world(frame, box.centre), normalized(quat_mul(frame.rot, box.rot)),
            {box.half.x * std::fabs(frame.scale.x), box.half.y * std::fabs(frame.scale.y),
             box.half.z * std::fabs(frame.scale.z)}};
}

f32 box_ring_radius(const Obb& box) { return std::max(length(box.half) * 1.15f, 0.1f); }

Obb box_handle_extent(const Obb& box, f32 handle_radius) {
    const f32 least = 2.f * handle_radius;
    return {box.pos, box.rot, {std::max(box.half.x, least), std::max(box.half.y, least), std::max(box.half.z, least)}};
}

BoxValue drag_box(const BoxValue& start, const Trs& frame, const BoxHit& grab, const Ray& press, const Ray& now,
                  f32 grid, f32 angle_deg) {
    BoxValue  out = start;
    const Obb world = box_world(start, frame);
    switch (grab.part) {
    case BoxPart::None: break;
    case BoxPart::Centre: {
        const Vec3 normal = mul(press.dir, -1.f);
        const auto p0 = drag_plane_point(press, world.pos, normal);
        const auto p1 = drag_plane_point(now, world.pos, normal);
        if (!p0 || !p1) break;
        const Vec3 moved = world_to_local(frame, add(world.pos, sub(*p1, *p0)));
        for (u8 axis = 0; axis < 3; ++axis) {
            component(out.centre, axis) =
                component(start.centre, axis) + snap(component(moved, axis) - component(start.centre, axis), grid);
        }
        break;
    }
    case BoxPart::Face: {
        const f32  sign = grab.negative ? -1.f : 1.f;
        const Vec3 axis_w = mul(rotate(world.rot, unit_axis(grab.axis)), sign);
        const Vec3 face_w = add(world.pos, mul(axis_w, component(world.half, grab.axis)));
        // The plane holding the face's axis that faces the camera most.
        const Vec3 normal = cross(axis_w, cross(press.dir, axis_w));
        if (length(normal) < kParallel) break;
        const auto p0 = drag_plane_point(press, face_w, mul(normal, 1.f / length(normal)));
        const auto p1 = drag_plane_point(now, face_w, mul(normal, 1.f / length(normal)));
        if (!p0 || !p1) break;
        const f32  moved_world = dot(sub(*p1, *p0), axis_w);
        const Vec3 local_axis = mul(rotate(start.rot, unit_axis(grab.axis)), sign);
        const Vec3 face_local = world_to_local(frame, face_w);
        f32 moved = snap(dot(sub(world_to_local(frame, add(face_w, mul(axis_w, moved_world))), face_local), local_axis), grid);
        f32& half = component(out.half, grab.axis);
        moved = std::max(moved, 2.f * (kMinHalf - half));
        half += moved * 0.5f;
        out.centre = add(start.centre, mul(local_axis, moved * 0.5f));
        break;
    }
    case BoxPart::Ring: {
        const Vec3 axis_w = rotate(world.rot, unit_axis(grab.axis));
        const auto p0 = drag_plane_point(press, world.pos, axis_w);
        const auto p1 = drag_plane_point(now, world.pos, axis_w);
        if (!p0 || !p1) break;
        const Vec3 from = sub(*p0, world.pos);
        const Vec3 to = sub(*p1, world.pos);
        if (length(from) < 1e-5f || length(to) < 1e-5f) break;
        f32 angle = std::atan2(dot(cross(from, to), axis_w), dot(from, to));
        if (angle_deg > 0.f) angle = snap(angle, angle_deg * kPi / 180.f);
        out.rot = normalized(quat_mul(start.rot, quat_axis_angle(unit_axis(grab.axis), angle)));
        break;
    }
    }
    return out;
}

Vec3 drag_point(const Vec3& start, const Ray& press, const Ray& now, f32 grid) {
    const Vec3 normal = mul(press.dir, -1.f);
    const auto p0 = drag_plane_point(press, start, normal);
    const auto p1 = drag_plane_point(now, start, normal);
    if (!p0 || !p1) return start;
    const Vec3 moved = sub(*p1, *p0);
    return {start.x + snap(moved.x, grid), start.y + snap(moved.y, grid), start.z + snap(moved.z, grid)};
}

PressTarget resolve_press(bool pressed, bool gizmo_hot, bool handle_hovered) {
    if (!pressed) return PressTarget::None;
    if (gizmo_hot) return PressTarget::Gizmo;
    if (handle_hovered && g_priority_guard) return PressTarget::Handle;
    return PressTarget::Viewport;
}

void set_handle_priority_guard(bool on) { g_priority_guard = on; }

}  // namespace echo::ui::inspect
