#include <echo/importers/mesh/interchange.hpp>

#include <cmath>

namespace echo::importers::mesh {
namespace {

// Row-major multiply: out = M * v.
Vec3 apply(const Basis3& b, Vec3 v) noexcept {
    return Vec3{b.m[0] * v.x + b.m[1] * v.y + b.m[2] * v.z,
                b.m[3] * v.x + b.m[4] * v.y + b.m[5] * v.z,
                b.m[6] * v.x + b.m[7] * v.y + b.m[8] * v.z};
}

// A unit quaternion as a row-major 3x3.
void quat_to_matrix(const Quat& q, f32 r[9]) noexcept {
    const f32 x = q.x, y = q.y, z = q.z, w = q.w;
    r[0] = 1.f - 2.f * (y * y + z * z);
    r[1] = 2.f * (x * y - z * w);
    r[2] = 2.f * (x * z + y * w);
    r[3] = 2.f * (x * y + z * w);
    r[4] = 1.f - 2.f * (x * x + z * z);
    r[5] = 2.f * (y * z - x * w);
    r[6] = 2.f * (x * z - y * w);
    r[7] = 2.f * (y * z + x * w);
    r[8] = 1.f - 2.f * (x * x + y * y);
}

// Shepperd's method: the branch picks the largest diagonal term so the divisor is never near zero,
// which is where the naive trace-only form loses every digit it has.
Quat matrix_to_quat(const f32 r[9]) noexcept {
    Quat q;
    const f32 trace = r[0] + r[4] + r[8];
    if (trace > 0.f) {
        const f32 s = std::sqrt(trace + 1.f) * 2.f;
        q.w = 0.25f * s;
        q.x = (r[7] - r[5]) / s;
        q.y = (r[2] - r[6]) / s;
        q.z = (r[3] - r[1]) / s;
    } else if (r[0] > r[4] && r[0] > r[8]) {
        const f32 s = std::sqrt(1.f + r[0] - r[4] - r[8]) * 2.f;
        q.w = (r[7] - r[5]) / s;
        q.x = 0.25f * s;
        q.y = (r[1] + r[3]) / s;
        q.z = (r[2] + r[6]) / s;
    } else if (r[4] > r[8]) {
        const f32 s = std::sqrt(1.f + r[4] - r[0] - r[8]) * 2.f;
        q.w = (r[2] - r[6]) / s;
        q.x = (r[1] + r[3]) / s;
        q.y = 0.25f * s;
        q.z = (r[5] + r[7]) / s;
    } else {
        const f32 s = std::sqrt(1.f + r[8] - r[0] - r[4]) * 2.f;
        q.w = (r[3] - r[1]) / s;
        q.x = (r[2] + r[6]) / s;
        q.y = (r[5] + r[7]) / s;
        q.z = 0.25f * s;
    }
    return q;
}

}  // namespace

Basis3 basis_matrix(SourceBasis basis) noexcept {
    switch (basis) {
        case SourceBasis::ZupRightHanded:
            // Rx(-90 deg). (x, y, z) -> (x, z, -y). MEASURED against Blender 5.0.1's own glTF
            // exporter; see the enum's comment for the extents that pin it.
            return Basis3{{1.f, 0.f, 0.f,
                           0.f, 0.f, 1.f,
                           0.f, -1.f, 0.f}};
        case SourceBasis::YupRightHanded:
        default: return Basis3{};
    }
}

f32 basis_determinant(const Basis3& b) noexcept {
    return b.m[0] * (b.m[4] * b.m[8] - b.m[5] * b.m[7])
           - b.m[1] * (b.m[3] * b.m[8] - b.m[5] * b.m[6])
           + b.m[2] * (b.m[3] * b.m[7] - b.m[4] * b.m[6]);
}

Vec3 convert_point(const Basis3& b, f32 unit_scale, Vec3 v) noexcept {
    const Vec3 r = apply(b, v);
    return Vec3{r.x * unit_scale, r.y * unit_scale, r.z * unit_scale};
}

// ★ A DIRECTION IS NOT A LENGTH. Scaling a normal by the unit scale is how a "unit" normal stops
//   being one, and a renormalised-somewhere-later normal is a shading bug nobody can attribute.
Vec3 convert_direction(const Basis3& b, Vec3 v) noexcept { return apply(b, v); }

Vec4 convert_tangent(const Basis3& b, Vec4 t) noexcept {
    const Vec3 r = apply(b, Vec3{t.x, t.y, t.z});
    return Vec4{r.x, r.y, r.z, t.w};
}

Trs convert_trs(const Basis3& b, f32 unit_scale, const Trs& in) noexcept {
    Trs out;
    out.pos = convert_point(b, unit_scale, in.pos);

    // R' = M R M^T. Doing the translation alone is the bug this function exists to prevent: every
    // rotated node keeps its SOURCE orientation while its position moves, which reads as "some
    // objects are wrong" rather than as a basis error.
    f32 r[9];
    quat_to_matrix(in.rot, r);
    f32 mr[9];
    for (int row = 0; row < 3; ++row) {
        for (int col = 0; col < 3; ++col) {
            f32 sum = 0.f;
            for (int k = 0; k < 3; ++k) sum += b.m[row * 3 + k] * r[k * 3 + col];
            mr[row * 3 + col] = sum;
        }
    }
    f32 out_r[9];
    for (int row = 0; row < 3; ++row) {
        for (int col = 0; col < 3; ++col) {
            f32 sum = 0.f;
            // M^T's (k, col) element is M's (col, k).
            for (int k = 0; k < 3; ++k) sum += mr[row * 3 + k] * b.m[col * 3 + k];
            out_r[row * 3 + col] = sum;
        }
    }
    out.rot = matrix_to_quat(out_r);

    // M diag(s) M^T is diagonal for a signed permutation M, with s'_i = sum_j M_ij^2 s_j. A scale
    // is a magnitude per axis, so it PERMUTES with the axes and never changes sign.
    const f32 s[3] = {in.scale.x, in.scale.y, in.scale.z};
    f32 out_s[3]{};
    for (int row = 0; row < 3; ++row) {
        for (int col = 0; col < 3; ++col) {
            out_s[row] += b.m[row * 3 + col] * b.m[row * 3 + col] * s[col];
        }
    }
    out.scale = Vec3{out_s[0], out_s[1], out_s[2]};
    return out;
}

}  // namespace echo::importers::mesh
