#include <ui/box_select.hpp>

#include <algorithm>
#include <cmath>

namespace echo::ui {
namespace {

f32 axis_coverage(f32 lo, f32 hi, f32 box_lo, f32 box_hi) {
    if (hi <= lo) return lo >= box_lo && lo <= box_hi ? 1.f : 0.f;
    return std::max(std::min(hi, box_hi) - std::max(lo, box_lo), 0.f) / (hi - lo);
}

}  // namespace

std::optional<ScreenRect> clip_to_image(ScreenRect rect, f32 width, f32 height) {
    if (rect.x1 < 0.f || rect.y1 < 0.f || rect.x0 > width || rect.y0 > height) return std::nullopt;
    return ScreenRect{std::max(rect.x0, 0.f), std::max(rect.y0, 0.f), std::min(rect.x1, width), std::min(rect.y1, height)};
}

std::optional<ScreenRect> projected_rect(const render::FlyCamera& camera, const Aabb& bounds, f32 width, f32 height) {
    if (width <= 0.f || height <= 0.f) return std::nullopt;
    const Vec3 forward = camera.forward();
    const Vec3 right = camera.right();
    const Vec3 up = camera.up();

    Vec3 view[8];   // x right, y up, z depth along forward
    for (u32 c = 0; c < 8; ++c) {
        const Vec3 corner{(c & 1) ? bounds.hi.x : bounds.lo.x, (c & 2) ? bounds.hi.y : bounds.lo.y,
                          (c & 4) ? bounds.hi.z : bounds.lo.z};
        const Vec3 to = render::vec3_sub(corner, camera.eye);
        view[c] = Vec3{render::vec3_dot(to, right), render::vec3_dot(to, up), render::vec3_dot(to, forward)};
    }

    // The box cut by the near plane is convex, so its corners are the corners in front plus where the
    // 12 edges cross the plane.
    Vec3 kept[8 + 12];
    u32  count = 0;
    const f32 znear = camera.znear;
    for (u32 c = 0; c < 8; ++c) {
        if (view[c].z >= znear) kept[count++] = view[c];
        for (u32 axis = 1; axis < 8; axis <<= 1) {
            if (c & axis) continue;
            const Vec3 a = view[c];
            const Vec3 b = view[c | axis];
            if ((a.z < znear) == (b.z < znear)) continue;
            const f32 t = (znear - a.z) / (b.z - a.z);
            kept[count++] = Vec3{a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t, znear};
        }
    }
    if (count == 0) return std::nullopt;

    const f32  tan_half = std::tan(0.5f * camera.fovy);
    const f32  aspect = width / height;
    ScreenRect rect{INFINITY, INFINITY, -INFINITY, -INFINITY};
    for (u32 i = 0; i < count; ++i) {
        const Vec3 p = kept[i];
        // An Ortho view divides by its half height where a perspective one divides by depth * tan(fovy / 2).
        const f32  scale = camera.projection == render::Projection::Ortho ? camera.ortho_height * 0.5f : p.z * tan_half;
        const f32  x = (p.x / (scale * aspect) + 1.f) * 0.5f * width;
        const f32  y = (1.f - p.y / scale) * 0.5f * height;
        rect = {std::min(rect.x0, x), std::min(rect.y0, y), std::max(rect.x1, x), std::max(rect.y1, y)};
    }
    return clip_to_image(rect, width, height);
}

f32 box_coverage(ScreenRect object, ScreenRect box) {
    return axis_coverage(object.x0, object.x1, box.x0, box.x1) * axis_coverage(object.y0, object.y1, box.y0, box.y1);
}

std::vector<u32> rects_in_box(std::span<const std::optional<ScreenRect>> objects, ScreenRect box) {
    std::vector<u32> inside;
    for (u32 i = 0; i < objects.size(); ++i) {
        if (objects[i] && box_coverage(*objects[i], box) >= kBoxCoverage) inside.push_back(i);
    }
    return inside;
}

}  // namespace echo::ui
