#pragma once
// The viewport's drag box: which objects it takes. CPU only, so box_select_tests can drive it without a window.
#include <optional>
#include <span>
#include <vector>

#include <echo/renderer/camera.hpp>

namespace echo::ui {

// An object joins the box when at least this share of its on-screen rectangle lies inside it.
inline constexpr f32 kBoxCoverage = 0.6f;

struct ScreenRect {
    f32 x0{}, y0{}, x1{}, y1{};   // image pixels, x0 <= x1 and y0 <= y1
};

// `rect` cut to the width x height image; empty when none of it is on the image.
std::optional<ScreenRect> clip_to_image(ScreenRect rect, f32 width, f32 height);

// Where `bounds` lands on a width x height image seen by `camera` (the projection ray_through_pixel inverts):
// its 8 corners projected, the part in front of the near plane only, clipped to the image. Empty when nothing
// of it is both in front of the camera and on the image.
std::optional<ScreenRect> projected_rect(const render::FlyCamera& camera, const Aabb& bounds, f32 width, f32 height);

// The share of `object` inside `box`, per axis multiplied; an axis with no extent counts 1 inside, 0 outside.
f32 box_coverage(ScreenRect object, ScreenRect box);

// Indices of the `objects` with at least kBoxCoverage inside `box`, in order. Empty entries never qualify.
std::vector<u32> rects_in_box(std::span<const std::optional<ScreenRect>> objects, ScreenRect box);

}  // namespace echo::ui
