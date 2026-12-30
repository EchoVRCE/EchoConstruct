#include "internal/cascade_fit.hpp"

#include <algorithm>
#include <array>
#include <cmath>

namespace echo::render {
namespace {

struct D3 {
    double x, y, z;
};
D3 operator+(D3 a, D3 b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
D3 operator-(D3 a, D3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
D3 operator*(D3 a, double s) { return {a.x * s, a.y * s, a.z * s}; }
double dot(D3 a, D3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
double length(D3 a) { return std::sqrt(dot(a, a)); }
D3 cross(D3 a, D3 b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
D3 d3(Vec3 v) { return {v.x, v.y, v.z}; }

using M4 = std::array<std::array<double, 4>, 4>;

// Gauss-Jordan with partial pivoting; false when singular.
bool invert(M4 m, M4& out) {
    for (int r = 0; r < 4; ++r)
        for (int c = 0; c < 4; ++c) out[r][c] = r == c ? 1.0 : 0.0;
    for (int col = 0; col < 4; ++col) {
        int pivot = col;
        for (int r = col + 1; r < 4; ++r)
            if (std::fabs(m[r][col]) > std::fabs(m[pivot][col])) pivot = r;
        if (!(std::fabs(m[pivot][col]) > 1e-300)) return false;
        std::swap(m[col], m[pivot]);
        std::swap(out[col], out[pivot]);
        const double inv = 1.0 / m[col][col];
        for (int c = 0; c < 4; ++c) {
            m[col][c] *= inv;
            out[col][c] *= inv;
        }
        for (int r = 0; r < 4; ++r) {
            if (r == col) continue;
            const double f = m[r][col];
            for (int c = 0; c < 4; ++c) {
                m[r][c] -= f * m[col][c];
                out[r][c] -= f * out[col][c];
            }
        }
    }
    return true;
}

D3 transform_point(const M4& m, D3 p) {
    double v[4];
    for (int r = 0; r < 4; ++r) v[r] = m[r][0] * p.x + m[r][1] * p.y + m[r][2] * p.z + m[r][3];
    return {v[0] / v[3], v[1] / v[3], v[2] / v[3]};
}

bool finite(D3 v) { return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z); }

}  // namespace

CascadeFit fit_cascades(const Mat4& view_proj, Vec3 eye_in, Vec3 sun_direction, f32 filter_size) {
    CascadeFit fit;
    M4 clip{};
    for (int r = 0; r < 4; ++r)
        for (int c = 0; c < 4; ++c) clip[r][c] = view_proj.m[r][c];
    M4 unproject{};
    if (!invert(clip, unproject)) return fit;

    const D3 eye = d3(eye_in);
    // Whichever clip depth lands nearer the eye is the near plane (the preview projects reverse-Z).
    const bool near_is_zero = length(transform_point(unproject, {0, 0, 0}) - eye) < length(transform_point(unproject, {0, 0, 1}) - eye);
    const double near_ndc = near_is_zero ? 0.0 : 1.0;
    const double far_ndc = near_is_zero ? 1.0 : 0.0;
    const D3 far_centre = transform_point(unproject, {0, 0, far_ndc}) - eye;
    const D3 forward = far_centre * (1.0 / length(far_centre));
    const double znear = dot(transform_point(unproject, {0, 0, near_ndc}) - eye, forward);
    const double zfar = dot(far_centre, forward);
    const double zmin = znear;
    const double zmax = std::min(zfar, static_cast<double>(kCascadeDistance * kCascadeDistanceScale));
    if (!finite(forward) || !(zmin > 0.0) || !(zmax > zmin)) return fit;

    // Each frustum corner ray, scaled so `eye + ray * d` sits at view depth d.
    D3 rays[4];
    const double corner_ndc[4][2] = {{-1, -1}, {1, -1}, {-1, 1}, {1, 1}};
    for (int k = 0; k < 4; ++k) {
        const D3 a = transform_point(unproject, {corner_ndc[k][0], corner_ndc[k][1], near_ndc}) - eye;
        rays[k] = a * (1.0 / dot(a, forward));
    }

    const D3 sun = d3(sun_direction) * (1.0 / length(d3(sun_direction)));
    const D3 to_light = sun * -1.0;
    const D3 x_raw = cross(to_light, D3{0, 1, 0});
    if (!finite(sun) || !(length(x_raw) > 1e-9)) return fit;
    const D3 x_axis = x_raw * (1.0 / length(x_raw));
    const D3 y_raw = cross(x_axis, to_light);
    const D3 y_axis = y_raw * (1.0 / length(y_raw));
    const D3 z_axis = sun;

    const u32 count = std::clamp(kMaxShadowCascades, 1u, kMaxCascades);
    const double half_res = kCascadeResolution * 0.5;
    const double margin = ((static_cast<double>(filter_size) + 1.0) * 0.5 * kShadowFilterScale + half_res) / half_res;
    double splits[kMaxCascades]{};
    for (u32 i = 1; i <= count; ++i) {
        const double t = static_cast<double>(i) / count;
        const double uniform = zmin + t * (zmax - zmin);
        const double logarithmic = zmin * std::pow(zmax / zmin, t);
        splits[i - 1] = uniform + (logarithmic - uniform) * 0.5;
    }

    M4 uvz[kMaxCascades]{};
    for (u32 c = 0; c < count; ++c) {
        const double depths[2] = {c == 0 ? zmin : splits[c - 1], splits[c]};
        D3 corners[8];
        D3 centre{0, 0, 0};
        for (int d = 0; d < 2; ++d)
            for (int k = 0; k < 4; ++k) {
                corners[d * 4 + k] = eye + rays[k] * depths[d];
                centre = centre + corners[d * 4 + k];
            }
        centre = centre * (1.0 / 8.0);
        double reach = 0.0;
        for (const D3& p : corners) reach = std::max(reach, length(p - centre));
        const double radius = std::ceil(reach * 16.0) / 16.0;

        // lookAt rows X, Y, Z from `centre - sun * radius`; orthographic x, y in +-radius * K with x
        // mirrored (m00 = 2 / (minX - maxX)), z in [0, 2 radius]; then the world origin snapped to a texel.
        const D3 light_eye = centre - sun * radius;
        const double half_extent = radius * margin;
        double rows[3][4] = {
            {-x_axis.x / half_extent, -x_axis.y / half_extent, -x_axis.z / half_extent, dot(light_eye, x_axis) / half_extent},
            {y_axis.x / half_extent, y_axis.y / half_extent, y_axis.z / half_extent, -dot(light_eye, y_axis) / half_extent},
            {z_axis.x / (2 * radius), z_axis.y / (2 * radius), z_axis.z / (2 * radius), -dot(light_eye, z_axis) / (2 * radius)}};
        for (int r = 0; r < 2; ++r) {
            const double origin = rows[r][3] * half_res;
            rows[r][3] += (std::floor(origin + 0.5) - origin) / half_res;
        }
        Mat4& caster = fit.caster_view_proj[c];
        for (int r = 0; r < 3; ++r)
            for (int k = 0; k < 4; ++k) caster.m[r][k] = static_cast<f32>(rows[r][k]);
        caster.m[3][3] = 1.f;
        // The texture bias: u = 0.5 x + 0.5, v = -0.5 y + 0.5, z = z.
        for (int k = 0; k < 4; ++k) {
            uvz[c][0][k] = 0.5 * rows[0][k] + (k == 3 ? 0.5 : 0.0);
            uvz[c][1][k] = -0.5 * rows[1][k] + (k == 3 ? 0.5 : 0.0);
            uvz[c][2][k] = rows[2][k];
        }
        uvz[c][3] = {0, 0, 0, 1};
        fit.splits[c] = static_cast<f32>(splits[c]);
    }

    for (int r = 0; r < 3; ++r)
        for (int k = 0; k < 4; ++k) fit.uvz_rows[r][k] = static_cast<f32>(uvz[0][r][k]);
    fit.offsets[0][0] = fit.offsets[0][1] = fit.offsets[0][2] = 0.f;
    fit.scales[0][0] = fit.scales[0][1] = fit.scales[0][2] = 1.f;
    for (u32 c = 1; c < count; ++c) {
        M4 texture_to_world{};
        if (!invert(uvz[c], texture_to_world)) return CascadeFit{};
        const D3 p0 = transform_point(uvz[0], transform_point(texture_to_world, {0, 0, 0}));
        const D3 p1 = transform_point(uvz[0], transform_point(texture_to_world, {1, 1, 1}));
        const double lo[3] = {p0.x, p0.y, p0.z};
        const double hi[3] = {p1.x, p1.y, p1.z};
        for (int a = 0; a < 3; ++a) {
            fit.offsets[c][a] = static_cast<f32>(-lo[a]);
            fit.scales[c][a] = static_cast<f32>(1.0 / (hi[a] - lo[a]));
        }
    }
    for (u32 c = 0; c < count; ++c) fit.scales[c][3] = static_cast<f32>(margin);
    fit.eye_forward = {static_cast<f32>(forward.x), static_cast<f32>(forward.y), static_cast<f32>(forward.z)};
    fit.count = count;
    return fit;
}

CascadeBlur cascade_blur(f32 filter_size) {
    CascadeBlur blur;
    blur.width = std::min(std::max(kShadowFilterScale * filter_size, 1.f), 9.f);
    blur.radius = static_cast<u32>(blur.width * 0.5f + 0.499f);
    blur.enabled = blur.width > 1.f;
    return blur;
}

}  // namespace echo::render
