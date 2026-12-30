#include <echo/renderer/affine.hpp>

#include <cmath>

namespace echo::render {

Affine affine_from_trs(const Trs& trs) noexcept {
    const Quat& q = trs.rot;
    const f32   r[3][3] = {
        {1.f - 2.f * (q.y * q.y + q.z * q.z), 2.f * (q.x * q.y - q.w * q.z), 2.f * (q.x * q.z + q.w * q.y)},
        {2.f * (q.x * q.y + q.w * q.z), 1.f - 2.f * (q.x * q.x + q.z * q.z), 2.f * (q.y * q.z - q.w * q.x)},
        {2.f * (q.x * q.z - q.w * q.y), 2.f * (q.y * q.z + q.w * q.x), 1.f - 2.f * (q.x * q.x + q.y * q.y)}};
    const f32 scale[3] = {trs.scale.x, trs.scale.y, trs.scale.z};
    const f32 pos[3] = {trs.pos.x, trs.pos.y, trs.pos.z};
    Affine    out;
    for (int row = 0; row < 3; ++row) {
        for (int col = 0; col < 3; ++col) out.m[row * 4 + col] = r[row][col] * scale[col];
        out.m[row * 4 + 3] = pos[row];
    }
    return out;
}

Affine affine_mul(const Affine& a, const Affine& b) noexcept {
    Affine out;
    for (int row = 0; row < 3; ++row) {
        const f32* ar = a.m + row * 4;
        for (int col = 0; col < 4; ++col) {
            f32 sum = ar[0] * b.m[col] + ar[1] * b.m[4 + col] + ar[2] * b.m[8 + col];
            if (col == 3) sum += ar[3];
            out.m[row * 4 + col] = sum;
        }
    }
    return out;
}

bool affine_inverse(const Affine& a, Affine& out) noexcept {
    const f32* m = a.m;
    const f32  c00 = m[5] * m[10] - m[6] * m[9];
    const f32  c01 = m[6] * m[8] - m[4] * m[10];
    const f32  c02 = m[4] * m[9] - m[5] * m[8];
    const f32  det = m[0] * c00 + m[1] * c01 + m[2] * c02;
    if (!std::isfinite(det) || std::fabs(det) < 1e-12f) return false;
    const f32 inv = 1.f / det;
    Affine    r;
    r.m[0] = c00 * inv;
    r.m[1] = (m[2] * m[9] - m[1] * m[10]) * inv;
    r.m[2] = (m[1] * m[6] - m[2] * m[5]) * inv;
    r.m[4] = c01 * inv;
    r.m[5] = (m[0] * m[10] - m[2] * m[8]) * inv;
    r.m[6] = (m[2] * m[4] - m[0] * m[6]) * inv;
    r.m[8] = c02 * inv;
    r.m[9] = (m[1] * m[8] - m[0] * m[9]) * inv;
    r.m[10] = (m[0] * m[5] - m[1] * m[4]) * inv;
    for (int row = 0; row < 3; ++row) {
        const f32* rr = r.m + row * 4;
        r.m[row * 4 + 3] = -(rr[0] * m[3] + rr[1] * m[7] + rr[2] * m[11]);
    }
    out = r;
    return true;
}

Vec3 affine_point(const Affine& a, Vec3 p) noexcept {
    return Vec3{a.m[0] * p.x + a.m[1] * p.y + a.m[2] * p.z + a.m[3],
                a.m[4] * p.x + a.m[5] * p.y + a.m[6] * p.z + a.m[7],
                a.m[8] * p.x + a.m[9] * p.y + a.m[10] * p.z + a.m[11]};
}

Vec3 affine_vector(const Affine& a, Vec3 v) noexcept {
    return Vec3{a.m[0] * v.x + a.m[1] * v.y + a.m[2] * v.z,
                a.m[4] * v.x + a.m[5] * v.y + a.m[6] * v.z,
                a.m[8] * v.x + a.m[9] * v.y + a.m[10] * v.z};
}

Vec3 affine_translation(const Affine& a) noexcept { return Vec3{a.m[3], a.m[7], a.m[11]}; }

Affine affine_from_mat4(const Mat4& m) noexcept {
    Affine out;
    for (int row = 0; row < 3; ++row) {
        for (int col = 0; col < 4; ++col) out.m[row * 4 + col] = m.m[row][col];
    }
    return out;
}

Mat4 mat4_from_affine(const Affine& a) noexcept {
    Mat4 out = mat4_identity();
    for (int row = 0; row < 3; ++row) {
        for (int col = 0; col < 4; ++col) out.m[row][col] = a.m[row * 4 + col];
    }
    return out;
}

}  // namespace echo::render
