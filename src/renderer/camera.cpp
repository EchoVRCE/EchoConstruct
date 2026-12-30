#include <echo/renderer/camera.hpp>

#include <algorithm>
#include <cmath>

namespace echo::render {
namespace {

constexpr f32 kPi = 3.14159265358979323846f;
// One tick short of straight up. At exactly ±90° the view basis is degenerate, because forward
// becomes parallel to kWorldUp and `right` collapses to a zero vector.
constexpr f32 kPitchLimit = kPi * 0.5f - 0.001f;

Quat quat_mul(const Quat& a, const Quat& b) noexcept {
    return Quat{a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y,
                a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
                a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w,
                a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z};
}

Vec3 quat_rotate(const Quat& q, Vec3 v) noexcept {
    const Vec3 u{q.x, q.y, q.z};
    const f32  s = q.w;
    const Vec3 a = vec3_scale(u, 2.f * vec3_dot(u, v));
    const Vec3 b = vec3_scale(v, s * s - vec3_dot(u, u));
    const Vec3 c = vec3_scale(vec3_cross(u, v), 2.f * s);
    return vec3_add(vec3_add(a, b), c);
}

}  // namespace

Mat4 mat4_identity() noexcept {
    Mat4 out;
    for (int i = 0; i < 4; ++i) out.m[i][i] = 1.f;
    return out;
}

Mat4 mat4_mul(const Mat4& a, const Mat4& b) noexcept {
    Mat4 out;
    for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 4; ++c) {
            f32 sum = 0.f;
            for (int k = 0; k < 4; ++k) sum += a.m[r][k] * b.m[k][c];
            out.m[r][c] = sum;
        }
    }
    return out;
}

Vec4 mat4_transform(const Mat4& a, const Vec4& v) noexcept {
    const f32 in[4] = {v.x, v.y, v.z, v.w};
    f32       out[4]{};
    for (int r = 0; r < 4; ++r) {
        for (int k = 0; k < 4; ++k) out[r] += a.m[r][k] * in[k];
    }
    return Vec4{out[0], out[1], out[2], out[3]};
}

Vec3 vec3_add(Vec3 a, Vec3 b) noexcept { return Vec3{a.x + b.x, a.y + b.y, a.z + b.z}; }
Vec3 vec3_sub(Vec3 a, Vec3 b) noexcept { return Vec3{a.x - b.x, a.y - b.y, a.z - b.z}; }
Vec3 vec3_scale(Vec3 a, f32 s) noexcept { return Vec3{a.x * s, a.y * s, a.z * s}; }

Vec3 vec3_cross(Vec3 a, Vec3 b) noexcept {
    return Vec3{a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x};
}

f32 vec3_dot(Vec3 a, Vec3 b) noexcept { return a.x * b.x + a.y * b.y + a.z * b.z; }
f32 vec3_length(Vec3 a) noexcept { return std::sqrt(vec3_dot(a, a)); }

Vec3 vec3_normalize(Vec3 a) noexcept {
    const f32 len = vec3_length(a);
    return len > 0.f ? vec3_scale(a, 1.f / len) : Vec3{};
}

namespace {

Mat4 view_from_basis(Vec3 eye, Vec3 right, Vec3 up, Vec3 forward) noexcept {
    Mat4 out = mat4_identity();
    const Vec3 axes[3] = {right, up, forward};
    for (int r = 0; r < 3; ++r) {
        out.m[r][0] = axes[r].x;
        out.m[r][1] = axes[r].y;
        out.m[r][2] = axes[r].z;
        out.m[r][3] = -vec3_dot(axes[r], eye);
    }
    return out;
}

}  // namespace

Mat4 look_to_rh(Vec3 eye, Vec3 forward, Vec3 up) noexcept {
    const Vec3 f = vec3_normalize(forward);
    const Vec3 r = vec3_normalize(vec3_cross(f, up));   // ★ forward × up — this is the handedness
    return view_from_basis(eye, r, vec3_cross(r, f), f);
}

Mat4 look_to_lh_control(Vec3 eye, Vec3 forward, Vec3 up) noexcept {
    const Vec3 f = vec3_normalize(forward);
    const Vec3 r = vec3_normalize(vec3_cross(up, f));   // the mirrored operand order
    return view_from_basis(eye, r, vec3_cross(f, r), f);
}

Mat4 perspective_lh(f32 fovy_radians, f32 aspect, f32 znear, f32 zfar) noexcept {
    const f32 h = 1.f / std::tan(fovy_radians * 0.5f);
    Mat4      out{};
    out.m[0][0] = h / aspect;
    out.m[1][1] = h;
    out.m[3][2] = 1.f;   // clip.w = view.z
    if (kReverseZ) {
        out.m[2][2] = znear / (znear - zfar);
        out.m[2][3] = zfar * znear / (zfar - znear);
    } else {
        out.m[2][2] = zfar / (zfar - znear);
        out.m[2][3] = -znear * zfar / (zfar - znear);
    }
    return out;
}

Mat4 orthographic_lh(f32 height, f32 aspect, f32 znear, f32 zfar) noexcept {
    const f32 half_h = std::max(height, 1e-3f) * 0.5f;
    Mat4      out{};
    out.m[0][0] = 1.f / (half_h * aspect);
    out.m[1][1] = 1.f / half_h;
    out.m[3][3] = 1.f;   // clip.w = 1
    if (kReverseZ) {
        out.m[2][2] = -1.f / (zfar - znear);
        out.m[2][3] = zfar / (zfar - znear);
    } else {
        out.m[2][2] = 1.f / (zfar - znear);
        out.m[2][3] = -znear / (zfar - znear);
    }
    return out;
}

bool is_orthographic(const Mat4& view_proj) noexcept {
    const f32 (&w)[4] = view_proj.m[3];
    return w[0] * w[0] + w[1] * w[1] + w[2] * w[2] <= 1e-12f * w[3] * w[3];
}

std::array<f32, 2> depth_linearisation(const Mat4& view_proj, Vec3 eye) noexcept {
    const f32 (&z)[4] = view_proj.m[2];
    const f32 (&w)[4] = view_proj.m[3];
    if (is_orthographic(view_proj) && !g_mutant_depth_ortho_unguarded) {
        // d = (z . p + z3) / w3 changes by |z.xyz| / |w3| per metre along the view axis.
        const f32 slab = std::fabs(w[3]) / std::sqrt(z[0] * z[0] + z[1] * z[1] + z[2] * z[2]);
        const f32 eye_depth = (z[0] * eye.x + z[1] * eye.y + z[2] * eye.z + z[3]) / w[3];
        f32       far_depth = slab * std::max(std::fabs(eye_depth), std::fabs(1.f - eye_depth));
        if (!std::isfinite(far_depth)) far_depth = 0.f;
        return {-1.f, 2.f * (far_depth + 1.f)};
    }
    const f32 a = (z[0] * w[0] + z[1] * w[1] + z[2] * w[2]) / (w[0] * w[0] + w[1] * w[1] + w[2] * w[2]);
    return {a, z[3] - a * w[3]};
}

Vec3 FlyCamera::forward() const noexcept {
    const f32 cp = std::cos(pitch);
    return Vec3{cp * std::sin(yaw), std::sin(pitch), cp * std::cos(yaw)};
}

Vec3 FlyCamera::right() const noexcept { return vec3_normalize(vec3_cross(forward(), kWorldUp)); }
Vec3 FlyCamera::up() const noexcept { return vec3_cross(right(), forward()); }
Mat4 FlyCamera::view() const noexcept { return look_to_rh(eye, forward(), kWorldUp); }

Mat4 FlyCamera::proj(f32 aspect) const noexcept {
    if (projection == Projection::Ortho) return orthographic_lh(ortho_height, aspect, znear, zfar);
    return perspective_lh(fovy, aspect, znear, zfar);
}

Mat4 FlyCamera::view_proj(f32 aspect) const noexcept { return mat4_mul(proj(aspect), view()); }

void FlyCamera::look_at(Vec3 target) noexcept {
    const Vec3 d = vec3_sub(target, eye);
    const f32  horizontal = std::sqrt(d.x * d.x + d.z * d.z);
    yaw = std::atan2(d.x, d.z);
    pitch = std::clamp(std::atan2(d.y, horizontal), -kPitchLimit, kPitchLimit);
}

void FlyCamera::frame(const Aabb& box, f32 aspect) noexcept {
    const Vec3 centre = vec3_scale(vec3_add(box.lo, box.hi), 0.5f);
    const Vec3 extent = vec3_scale(vec3_sub(box.hi, box.lo), 0.5f);
    const f32  radius = std::max(vec3_length(extent), 0.5f);

    // ★ THE DEFAULT VIEW IS DERIVED FROM THE BOX'S OWN PROPORTIONS, and it looks DOWN.
    //   The first version used the unit-cube diagonal (1,1,1) for every level. That put the camera
    //   BELOW the floor on every map -- eye = centre - dir*d, so a positive dir.y is a negative
    //   eye.y -- and it laid a 157 m arena diagonally across a 16:9 frame, which fills neither axis.
    //   So: descend from the SHORTER horizontal axis, which puts the level's long axis across the
    //   wide axis of the screen, and elevate. The only magnitudes are unit components and a
    //   comparison of the box against itself; nothing here is tuned.
    const bool z_is_long = std::fabs(extent.z) >= std::fabs(extent.x);
    const Vec3 dir = vec3_normalize(z_is_long ? Vec3{1.f, -1.f, 0.f} : Vec3{0.f, -1.f, 1.f});

    // ★ FIT THE EIGHT CORNERS, NOT THE ENCLOSING SPHERE. A sphere fit is one line shorter and it
    //   wastes the frame on any level that is not roughly cubic: mpl_arena_a is 157 m long and 33 m
    //   wide, whose bounding sphere is nearly five times the width of the thing being looked at, so
    //   the arena arrived about a third of the frame across with the rest black. Solving each
    //   corner for the distance that just contains it is exact and costs eight iterations.
    const f32 half_v = fovy * 0.5f;
    const f32 half_h = std::atan(std::tan(half_v) * std::max(aspect, 0.01f));
    const f32 tan_v = std::tan(half_v);
    const f32 tan_h = std::tan(half_h);

    const Vec3 forward_axis = dir;
    const Vec3 right_axis = vec3_normalize(vec3_cross(kWorldUp, forward_axis));
    const Vec3 up_axis = vec3_cross(forward_axis, right_axis);

    f32 distance = 0.f;
    for (int corner = 0; corner < 8; ++corner) {
        const Vec3 offset{(corner & 1) ? extent.x : -extent.x, (corner & 2) ? extent.y : -extent.y,
                          (corner & 4) ? extent.z : -extent.z};
        const f32  along = vec3_dot(offset, forward_axis);
        const f32  across = std::fabs(vec3_dot(offset, right_axis));
        const f32  vertical = std::fabs(vec3_dot(offset, up_axis));
        distance = std::max(distance, across / tan_h - along);
        distance = std::max(distance, vertical / tan_v - along);
    }
    // A little air, so the bounds wireframe is inside the frame rather than exactly on its edge.
    distance = std::max(distance * 1.06f, radius * 0.5f);

    eye = vec3_sub(centre, vec3_scale(dir, distance));
    projection = Projection::Perspective;
    look_at(centre);
    zfar = std::max(distance + radius * 4.f, 100.f);
    speed = std::max(radius * 0.25f, 1.f);
}

void view_along_axis(FlyCamera& cam, AxisView axis, const Aabb& box, f32 aspect) noexcept {
    const Vec3 centre = vec3_scale(vec3_add(box.lo, box.hi), 0.5f);
    const Vec3 extent = vec3_scale(vec3_sub(box.hi, box.lo), 0.5f);
    cam.yaw = axis == AxisView::Side ? kPi * 0.5f : 0.f;
    cam.pitch = axis == AxisView::Top ? -kPitchLimit : 0.f;
    const f32 a = std::max(aspect, 0.01f);
    f32       half_wide = 0.f, half_tall = 0.f, half_deep = 0.f;
    switch (axis) {
        case AxisView::Top: half_wide = extent.x, half_tall = extent.z, half_deep = extent.y; break;
        case AxisView::Front: half_wide = extent.x, half_tall = extent.y, half_deep = extent.z; break;
        case AxisView::Side: half_wide = extent.z, half_tall = extent.y, half_deep = extent.x; break;
    }
    cam.ortho_height = std::max(2.f * std::max(half_tall, half_wide / a) * 1.06f, 1.f);
    // Behind the box's near face, so nothing of it is clipped by the near plane.
    const f32 standoff = half_deep + std::max(cam.ortho_height, 10.f);
    cam.eye = vec3_sub(centre, vec3_scale(cam.forward(), standoff));
    cam.zfar = std::max(standoff + half_deep * 4.f, 100.f);
    cam.projection = Projection::Ortho;
}

PixelRay pixel_ray(const FlyCamera& cam, f32 x, f32 y, u32 width, u32 height) noexcept {
    const f32 aspect = static_cast<f32>(width) / static_cast<f32>(std::max(height, 1u));
    const f32 ndc_x = 2.f * x / static_cast<f32>(std::max(width, 1u)) - 1.f;
    const f32 ndc_y = 1.f - 2.f * y / static_cast<f32>(std::max(height, 1u));
    if (cam.projection == Projection::Ortho && !g_mutant_ortho_perspective_ray) {
        const f32 half_h = cam.ortho_height * 0.5f;
        Vec3      origin = vec3_add(cam.eye, vec3_scale(cam.right(), ndc_x * half_h * aspect));
        origin = vec3_add(origin, vec3_scale(cam.up(), ndc_y * half_h));
        return PixelRay{origin, cam.forward()};
    }
    const f32 tan_half = std::tan(0.5f * cam.fovy);
    Vec3      dir = cam.forward();
    dir = vec3_add(dir, vec3_scale(cam.right(), ndc_x * tan_half * aspect));
    dir = vec3_add(dir, vec3_scale(cam.up(), ndc_y * tan_half));
    return PixelRay{cam.eye, vec3_normalize(dir)};
}

f32 metres_per_pixel(const FlyCamera& cam, f32 distance, f32 image_height) noexcept {
    const f32 rows = std::max(image_height, 1.f);
    if (cam.projection == Projection::Ortho) return cam.ortho_height / rows;
    return 2.f * distance * std::tan(cam.fovy * 0.5f) / rows;
}

void apply(FlyCamera& cam, const CameraInput& in) noexcept {
    cam.yaw += in.yaw_delta;
    if (cam.yaw > kPi) cam.yaw -= 2.f * kPi;
    if (cam.yaw < -kPi) cam.yaw += 2.f * kPi;
    cam.pitch = std::clamp(cam.pitch + in.pitch_delta, -kPitchLimit, kPitchLimit);

    const f32 step = cam.speed * in.speed_scale * in.dt;
    if (step == 0.f) return;
    cam.eye = vec3_add(cam.eye, vec3_scale(cam.forward(), in.forward * step));
    cam.eye = vec3_add(cam.eye, vec3_scale(cam.right(), in.strafe * step));
    cam.eye = vec3_add(cam.eye, vec3_scale(kWorldUp, in.lift * step));
}

CameraInput mouse_look(const FlyCamera& cam, f32 dx_pixels, f32 dy_pixels, f32 radians_per_pixel) noexcept {
    const Vec3 forward_as_yaw_grows{std::cos(cam.yaw), 0.f, -std::sin(cam.yaw)};
    const f32  towards_right = vec3_dot(forward_as_yaw_grows, cam.right()) < 0.f ? -1.f : 1.f;
    CameraInput turn;
    turn.yaw_delta = towards_right * dx_pixels * radians_per_pixel;
    turn.pitch_delta = -dy_pixels * radians_per_pixel;
    return turn;
}

void orbit(FlyCamera& cam, f32 pivot_distance, f32 dx_pixels, f32 dy_pixels, f32 radians_per_pixel) noexcept {
    const Vec3 pivot = vec3_add(cam.eye, vec3_scale(cam.forward(), pivot_distance));
    apply(cam, mouse_look(cam, dx_pixels, dy_pixels, radians_per_pixel));
    cam.eye = vec3_sub(pivot, vec3_scale(cam.forward(), pivot_distance));
}

Camera to_camera(const FlyCamera& cam) noexcept {
    const Quat qyaw{0.f, std::sin(cam.yaw * 0.5f), 0.f, std::cos(cam.yaw * 0.5f)};
    const Quat qpitch{-std::sin(cam.pitch * 0.5f), 0.f, 0.f, std::cos(cam.pitch * 0.5f)};
    Camera out;
    out.pose.eye = cam.eye;
    out.pose.rot = quat_mul(qyaw, qpitch);
    out.pose.fovy = cam.fovy;
    out.znear = cam.znear;
    out.zfar = cam.zfar;
    return out;
}

FlyCamera from_camera(const Camera& cam) noexcept {
    FlyCamera out;
    out.eye = cam.pose.eye;
    out.fovy = cam.pose.fovy;
    out.znear = cam.znear;
    out.zfar = cam.zfar;
    const Vec3 f = vec3_normalize(quat_rotate(cam.pose.rot, Vec3{0.f, 0.f, 1.f}));
    out.yaw = std::atan2(f.x, f.z);
    out.pitch = std::clamp(std::asin(std::clamp(f.y, -1.f, 1.f)), -kPitchLimit, kPitchLimit);
    return out;
}

}  // namespace echo::render
