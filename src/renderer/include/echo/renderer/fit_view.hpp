#pragma once
#include <span>

#include <echo/renderer/camera.hpp>

namespace echo::render {

// Moves the camera, without turning it, to where `points` just fill the frame. Perspective. `air` over 1 leaves a border.
void fit_points(FlyCamera&, std::span<const Vec3> points, f32 aspect, f32 air = 1.08f) noexcept;

}  // namespace echo::render
