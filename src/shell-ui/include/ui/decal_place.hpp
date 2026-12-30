#pragma once
// Where Add > Decal puts a decal: lying on the clicked surface, facing out of it, upright as the camera sees it.
#include <array>

#include <echo/foundation/primitives.hpp>

namespace echo::ui {

// A triangle's unit normal on the side `eye` is on; zero when it has no area.
Vec3 surface_normal(const std::array<Vec3, 3>& corners, Vec3 eye);

inline constexpr f32 kDecalSurfaceOffset = 0.01f;   // metres off the surface, along its normal

struct DecalPlacement {
    Vec3 pos;
    Quat rot;
};

// The game projects a decal along its local -Z and fades it as the surface turns from that axis (body_decal.hlsli),
// so local -Z takes the surface normal and local +Y the camera's up laid onto the surface (its forward when the up
// runs along the normal, as when looking straight down). A zero normal counts as world up.
DecalPlacement decal_placement(Vec3 point, Vec3 normal, Vec3 camera_up, Vec3 camera_forward);

void set_decal_ignores_normal(bool on);   // --add-mutant decal-ignores-normal: every decal lies flat, facing world up

}  // namespace echo::ui
