#pragma once

#include <echo/renderer/camera.hpp>

namespace echo::render {

// Row-major 3x4 acting on column vectors; column 3 is the translation. This is the layout of
// GpuInstance::world, so a world matrix is copied into an instance without reshuffling.
struct Affine {
    f32 m[12]{1.f, 0.f, 0.f, 0.f,
              0.f, 1.f, 0.f, 0.f,
              0.f, 0.f, 1.f, 0.f};
};

Affine affine_from_trs(const Trs&) noexcept;
Affine affine_mul(const Affine& a, const Affine& b) noexcept;   // a * b: b is applied first
// Returns false (and leaves `out` untouched) when the matrix is singular, e.g. a zero scale.
bool   affine_inverse(const Affine&, Affine& out) noexcept;
Vec3   affine_point(const Affine&, Vec3) noexcept;
Vec3   affine_vector(const Affine&, Vec3) noexcept;
Vec3   affine_translation(const Affine&) noexcept;
Affine affine_from_mat4(const Mat4&) noexcept;
Mat4   mat4_from_affine(const Affine&) noexcept;

}  // namespace echo::render
