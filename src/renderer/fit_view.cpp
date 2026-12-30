#include <echo/renderer/fit_view.hpp>

#include <algorithm>
#include <cmath>
#include <limits>

namespace echo::render {

void fit_points(FlyCamera& camera, std::span<const Vec3> points, f32 aspect, f32 air) noexcept {
    if (points.empty()) return;
    const Vec3 right = camera.right(), up = camera.up(), forward = camera.forward();
    const f32  tan_up = std::tan(camera.fovy * 0.5f) / air, tan_right = tan_up * aspect;

    // Along each screen axis every point bounds where the eye may stand; the deepest eye that satisfies all of them is
    // the closest view, and halfway between the two tightest bounds is its middle.
    constexpr f32 kFar = std::numeric_limits<f32>::max();
    struct Axis {
        f32 low{-kFar}, high{kFar};
        f32 deepest(f32 tan) const { return (high - low) / (2.f * tan); }
        f32 middle() const { return low * 0.5f + high * 0.5f; }
        void take(f32 at, f32 depth, f32 tan) {
            low = std::max(low, at - depth * tan);
            high = std::min(high, at + depth * tan);
        }
    } across, vertical;
    f32 nearest = kFar, farthest = -kFar;
    for (const Vec3 p : points) {
        const f32 depth = vec3_dot(p, forward);
        across.take(vec3_dot(p, right), depth, tan_right);
        vertical.take(vec3_dot(p, up), depth, tan_up);
        nearest = std::min(nearest, depth);
        farthest = std::max(farthest, depth);
    }
    const f32 depth = std::min({across.deepest(tan_right), vertical.deepest(tan_up), nearest - 2.f * camera.znear});
    camera.projection = Projection::Perspective;
    camera.eye = vec3_add(vec3_add(vec3_scale(right, across.middle()), vec3_scale(up, vertical.middle())), vec3_scale(forward, depth));
    camera.zfar = std::max(camera.zfar, (farthest - depth) * 1.5f);
}

}  // namespace echo::render
