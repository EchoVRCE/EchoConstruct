#pragma once

// The preview camera and the matrix algebra behind it. No graphics API, no window: this header is
// pure arithmetic so the handedness law below can be tested without a GPU, and so the offline
// fidelity harness computes the same clip position the shaders do.
//
// ★★ SR-AXIS-CONVENTION IS LOCKED: Y-up, metres, LEFT-HANDED view basis (D3D12).
//
//    The previous attempt shipped a horizontal mirror. our notes records the
//    diagnosis and the trap in one sentence: the mirror "is purely a view-basis handedness defect
//    (D3D12 left-handed vs an OpenGL right-handed camera); fixing it by negating a world axis at
//    import corrupts round-trip export" [SOLID]. So handedness is decided HERE, in the view basis,
//    world data is used exactly as stored, and `tests/preview_main.cpp` asserts the law with a
//    right-handed must-fail control. Nothing downstream is permitted a second opinion.

#include <array>

#include <echo_contracts.hpp>

namespace echo::render {

// Row-major, so `v' = M * v` and the memory image is what the shaders receive. Shaders are
// compiled with -Zpr for the same reason: one layout, no transpose anywhere in the chain.
struct Mat4 {
    f32 m[4][4]{};
};

Mat4 mat4_identity() noexcept;
Mat4 mat4_mul(const Mat4& a, const Mat4& b) noexcept;   // a then b applied as (a*b)*v
Vec4 mat4_transform(const Mat4&, const Vec4&) noexcept;

Vec3 vec3_add(Vec3, Vec3) noexcept;
Vec3 vec3_sub(Vec3, Vec3) noexcept;
Vec3 vec3_scale(Vec3, f32) noexcept;
Vec3 vec3_cross(Vec3, Vec3) noexcept;
f32  vec3_dot(Vec3, Vec3) noexcept;
f32  vec3_length(Vec3) noexcept;
Vec3 vec3_normalize(Vec3) noexcept;

// The world-up axis. Y, by SR-AXIS-CONVENTION, and named so a reader does not have to infer it
// from an index.
inline constexpr Vec3 kWorldUp{0.f, 1.f, 0.f};

// ★ REVERSE-Z. The near plane maps to 1 and the far plane to 0, with a GREATER-EQUAL depth test
//   and a 0 clear. A level spans ~200 m and the near plane is centimetres away; with a standard
//   [0,1] mapping and a D32_FLOAT buffer that costs most of the mantissa in the distance, which is
//   exactly where an editor viewport shows z-fighting. This is a property of the projection, not of
//   any pass, so it lives with the projection and every depth state is derived from it.
//
//   ★ SEAM: when the game's own depth convention is read out of its shaders (`05` §7), it is this
//   constant and the two comparison functions derived from it that change — not the pass structure.
inline constexpr bool kReverseZ = true;

// The game's view basis, measured against in-game frames at registered poses (PF1): the world is
// right-handed and the camera's right is forward x up, so a camera looking down +Z sees world +X on
// the LEFT. Clip space is still D3D12's (+z into the screen), so this view has determinant -1 and
// flips screen winding; the scene pass treats counter-clockwise as front-facing to match.
Mat4 look_to_rh(Vec3 eye, Vec3 forward, Vec3 up) noexcept;
// Left-handed perspective. Honours kReverseZ.
Mat4 perspective_lh(f32 fovy_radians, f32 aspect, f32 znear, f32 zfar) noexcept;
// Left-handed orthographic over a view `height` metres tall. Honours kReverseZ.
Mat4 orthographic_lh(f32 height, f32 aspect, f32 znear, f32 zfar) noexcept;
// clip.w does not vary with position: an orthographic view_proj.
bool is_orthographic(const Mat4& view_proj) noexcept;
// perviewcb k_projection_a / k_projection_b (a = f / (f - n), b = -n f / (f - n) for the game's
// [0, 1] depth), so that the stock programs' b / (d - a) is the view depth at device depth d. Read off view_proj, so
// a capture face is served too: clip.z = a clip.w + b with clip.w the view depth, (n / (n - f), n f / (f - n)) for
// the preview's reverse-Z. An orthographic depth is affine in d, which no (a, b) expresses, so a flat view gets a
// finite pair that puts the scene behind every pixel past the far plane: b / (d - a) lies in [far + 1, 2 far + 2]
// metres from `eye`, and a depth fade reads "nothing behind". The far plane needs the eye, which view_proj lacks.
std::array<f32, 2> depth_linearisation(const Mat4& view_proj, Vec3 eye) noexcept;
// --mutant ortho-unguarded: a flat view takes the perspective formula again, whose 0 / 0 is NaN.
inline bool g_mutant_depth_ortho_unguarded = false;
// The mirrored (left-handed) basis exists ONLY so the handedness control has something to be wrong
// with. It is never used to render. It is what the preview used before PF1, and the in-game
// witness in `tests/pose_witness_main.cpp` must score it as the mirror image.
Mat4 look_to_lh_control(Vec3 eye, Vec3 forward, Vec3 up) noexcept;

enum class Projection : u8 { Perspective, Ortho };

// A camera you fly. Angles in radians; yaw 0 looks down +Z, positive yaw turns towards +X.
struct FlyCamera {
    Vec3 eye{};
    f32  yaw{};
    f32  pitch{};
    f32  fovy{1.0471976f};      // 60 degrees
    f32  znear{0.05f};
    f32  zfar{2000.f};
    f32  speed{8.f};            // metres per second
    Projection projection{Projection::Perspective};
    f32  ortho_height{20.f};    // metres from the bottom of an Ortho view to its top

    Vec3 forward() const noexcept;
    Vec3 right() const noexcept;
    Vec3 up() const noexcept;
    Mat4 view() const noexcept;
    Mat4 proj(f32 aspect) const noexcept;
    Mat4 view_proj(f32 aspect) const noexcept;

    void look_at(Vec3 target) noexcept;
    // Places the camera so `box` fills the frame at this aspect, looking down -Z-ish at it from a
    // fixed relative direction. Derived from the content's own bounds: no authored pose. Perspective.
    void frame(const Aabb& box, f32 aspect) noexcept;
};

// The axis views: Top looks down -Y, Front down +Z, Side down +X.
enum class AxisView : u8 { Top, Front, Side };
// Switches to Ortho looking along `axis` at `box`'s centre, with the box filling the frame and the eye outside it.
// Top stops at the pitch limit (a hair off vertical), where the view basis is still defined.
void view_along_axis(FlyCamera&, AxisView axis, const Aabb& box, f32 aspect) noexcept;

// The ray through pixel (x, y) of a width x height view, pixel centres at +0.5, y down. Perspective rays start at
// the eye; Ortho rays start on the eye's plane under the pixel and all run along forward().
struct PixelRay {
    Vec3 origin{};
    Vec3 dir{};   // unit length
};
PixelRay pixel_ray(const FlyCamera&, f32 x, f32 y, u32 width, u32 height) noexcept;
// --view-mutant ortho-perspective-ray: Ortho rays are built as perspective ones, so view.ortho.pick must fail.
inline bool g_mutant_ortho_perspective_ray = false;

// World metres one pixel spans `distance` metres in front of the camera, in an image `image_height` pixels tall.
f32 metres_per_pixel(const FlyCamera&, f32 distance, f32 image_height) noexcept;

// One frame of camera intent, expressed without naming an input API so the same struct serves the
// Win32 host, a headless pose script and a future ImGui shell.
struct CameraInput {
    f32 forward{};        // -1..1, +1 = towards forward()
    f32 strafe{};         // -1..1, +1 = towards right()
    f32 lift{};           // -1..1, +1 = towards kWorldUp
    f32 yaw_delta{};      // radians this frame
    f32 pitch_delta{};    // radians this frame
    f32 speed_scale{1.f};
    f32 dt{};             // seconds
};

void apply(FlyCamera&, const CameraInput&) noexcept;

// Mouse-look in screen terms: +dx turns towards screen-right, +dy (screen-down) pitches down.
// The yaw sign is read from right(), so it follows the view basis instead of restating it.
CameraInput mouse_look(const FlyCamera&, f32 dx_pixels, f32 dy_pixels, f32 radians_per_pixel) noexcept;
// Turntable about the point `pivot_distance` along forward(); that point stays at screen centre.
void orbit(FlyCamera&, f32 pivot_distance, f32 dx_pixels, f32 dy_pixels, f32 radians_per_pixel) noexcept;

// The frozen contract's pose types are the wire format for a reproducible capture (`14` §6), so a
// pose written by a script and a pose flown by hand are the same value.
Camera    to_camera(const FlyCamera&) noexcept;
FlyCamera from_camera(const Camera&) noexcept;

}  // namespace echo::render
