#pragma once
// The editor viewport camera's vertical field of view, in degrees. The View menu, the settings file and the agent's
// `viewport` entity share this one value; the viewport applies it to its camera when it changes.
#include <algorithm>

#include <echo/foundation/primitives.hpp>

namespace echo::ui {

inline constexpr f32 kViewFovMinDeg = 20.f;
inline constexpr f32 kViewFovMaxDeg = 120.f;
inline constexpr f32 kViewFovDefaultDeg = 60.f;

inline f32& viewport_fov_storage() {
    static f32 degrees = kViewFovDefaultDeg;
    return degrees;
}
inline f32 viewport_fov_deg() { return viewport_fov_storage(); }
inline void set_viewport_fov_deg(f32 degrees) {
    if (degrees == degrees) viewport_fov_storage() = std::clamp(degrees, kViewFovMinDeg, kViewFovMaxDeg);
}

}  // namespace echo::ui
