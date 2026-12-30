#pragma once
// The sun cascades' CPU setup, as the engine's: practical splits, a sphere-stable orthographic fit per cascade, texel snapping, and the
// cascade-0-relative offsets and scales the pixel shader (cascade_term.hlsli) reads.

#include <echo/renderer/camera.hpp>

namespace echo::render {

inline constexpr u32 kCascadeResolution = 1024;   // cascaderesolution default
inline constexpr u32 kMaxCascades = 4;
// Per map in CGFSEffectsResource (cascadedistance, maxshadowcascades), which is not decoded: the engine
// defaults. gfxCascadeDist and shadowfilterscale are the settings defaults.
inline constexpr f32 kCascadeDistance = 150.f;
inline constexpr u32 kMaxShadowCascades = 4;
inline constexpr f32 kCascadeDistanceScale = 1.f;
inline constexpr f32 kShadowFilterScale = 1.f;

struct CascadeFit {
    u32  count{};                          // 0: the view could not be fitted
    Mat4 caster_view_proj[kMaxCascades];   // world -> caster clip, clip = M * (p, 1)
    f32  uvz_rows[3][4]{};                 // world -> cascade-0 uvz: row r . (p, 1)
    f32  splits[kMaxCascades]{};           // view depth at which each cascade ends
    f32  offsets[kMaxCascades][4]{};       // cascade-0 uvz -> cascade c: (p0 + offset) * scale
    f32  scales[kMaxCascades][4]{};        // w: the box margin factor K
    Vec3 eye_forward{};                    // the view's unit forward; depth = dot(p - eye, eye_forward)
};

// Fits the cascades to the perspective view `view_proj` seen from `eye` (its near and far planes are
// read back out of the matrix), for a sun travelling along `sun_direction` with SGLightParams +0x50
// filtersize `filter_size`.
CascadeFit fit_cascades(const Mat4& view_proj, Vec3 eye, Vec3 sun_direction, f32 filter_size);

// The engine's blur: width fs = clamp(shadowfilterscale * filtersize, 1, 9), radius n = int(fs/2 + 0.499);
// no blur unless fs > 1.
struct CascadeBlur {
    bool enabled{};
    u32  radius{};
    f32  width{};
};
CascadeBlur cascade_blur(f32 filter_size);

}  // namespace echo::render
