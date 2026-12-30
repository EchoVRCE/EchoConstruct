// The irradiance-volume bake's CPU half (BAKE design 4.4, BK8b): probe grid, dead-probe fill and the
// fit of each probe's SH to the stored lobe.

#include <echo/bakes/volume_bake.hpp>

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <thread>

#include <echo/bakes/gi_fit.hpp>
#include <echo/codecs/bc_decode.hpp>

namespace echo::bakes {
namespace {

// What dead fill averages: the SH and both visibilities, per probe.
struct Field { f32 v[29]{}; };

Field field_of(const ProbeSums& s, f32 inv) {
    Field f;
    for (int k = 0; k < 27; ++k) f.v[k] = s.sh[k] * inv;
    f.v[27] = s.dir_vis * inv;
    f.v[28] = s.light_vis * inv;
    return f;
}

// Jacobi passes over the dead set in x-fastest order, so the result does not depend on scheduling.
u32 fill_dead(const VolumeSpec& v, std::vector<Field>& fields, std::vector<u8>& live) {
    const u64 n = fields.size();
    u32 dead = 0;
    for (u8 l : live) dead += l == 0;
    if (dead == 0) return 0;
    const u64 sx = 1, sy = v.nx, sz = u64{v.nx} * v.ny;
    for (u32 pass = 0; pass < kDeadFillPasses; ++pass) {
        std::vector<std::pair<u64, Field>> filled;
        for (u64 i = 0; i < n; ++i) {
            if (live[i]) continue;
            const u32 x = static_cast<u32>(i % v.nx), y = static_cast<u32>(i / sy % v.ny), z = static_cast<u32>(i / sz);
            Field sum;
            u32 count = 0;
            const auto take = [&](bool inside, u64 j) {
                if (!inside || !live[j]) return;
                for (int k = 0; k < 29; ++k) sum.v[k] += fields[j].v[k];
                ++count;
            };
            take(x > 0, i - sx);
            take(x + 1 < v.nx, i + sx);
            take(y > 0, i - sy);
            take(y + 1 < v.ny, i + sy);
            take(z > 0, i - sz);
            take(z + 1 < v.nz, i + sz);
            if (count == 0) continue;
            for (int k = 0; k < 29; ++k) sum.v[k] /= static_cast<f32>(count);
            filled.emplace_back(i, sum);
        }
        if (filled.empty()) break;
        for (const auto& [i, f] : filled) {
            fields[i] = f;
            live[i] = 1;
        }
    }
    Field mean;
    u64 live_count = 0;
    for (u64 i = 0; i < n; ++i) {
        if (!live[i]) continue;
        for (int k = 0; k < 29; ++k) mean.v[k] += fields[i].v[k];
        ++live_count;
    }
    if (live_count > 0) {
        for (int k = 0; k < 29; ++k) mean.v[k] /= static_cast<f32>(live_count);
    } else {
        mean.v[27] = mean.v[28] = 1.0f;   // a volume wholly inside geometry: no light, no shadow
    }
    for (u64 i = 0; i < n; ++i)
        if (!live[i]) fields[i] = mean;
    return dead;
}

u16 half(f32 f) { return codecs::float_to_half(f); }

// One unsigned small float: `mantissa` bits, 5 exponent bits, bias 15, truncated toward zero.
u32 small_float(f32 f, u32 mantissa) {
    if (!(f > 0.0f)) return 0;   // negative, zero and NaN
    const u32 max = (0x1Eu << mantissa) | ((1u << mantissa) - 1);
    const u32 bits = std::bit_cast<u32>(f);
    const i32 exponent = static_cast<i32>((bits >> 23) & 0xFF) - 127 + 15;
    if (exponent >= 31) return max;
    const u32 drop = 23 - mantissa;
    u32 m = (bits & 0x7FFFFF) | 0x800000;   // with the implicit one
    u32 shift = drop;
    if (exponent <= 0) {
        shift += static_cast<u32>(1 - exponent);   // denormal: exponent field 0
        if (shift > 24) return 0;
    }
    const u32 kept = m >> shift;   // with the implicit one for a normal
    return exponent <= 0 ? kept : (static_cast<u32>(exponent) << mantissa) + (kept - (1u << mantissa));
}

}  // namespace

u64 volume_probe_count(const VolumeSpec& v) noexcept { return u64{v.nx} * v.ny * v.nz; }

Vec3 volume_probe_position(const VolumeSpec& v, u32 ix, u32 iy, u32 iz) noexcept {
    const Vec3 c = v.box.pos, h = v.box.half;
    const Quat q = v.box.rot;
    const f32 lx = h.x * ((2.0f * ix + 1.0f) / v.nx - 1.0f);
    const f32 ly = h.y * ((2.0f * iy + 1.0f) / v.ny - 1.0f);
    const f32 lz = h.z * ((2.0f * iz + 1.0f) / v.nz - 1.0f);
    const Vec3 ax{1.0f - 2.0f * (q.y * q.y + q.z * q.z), 2.0f * (q.x * q.y + q.w * q.z), 2.0f * (q.x * q.z - q.w * q.y)};
    const Vec3 ay{2.0f * (q.x * q.y - q.w * q.z), 1.0f - 2.0f * (q.x * q.x + q.z * q.z), 2.0f * (q.y * q.z + q.w * q.x)};
    const Vec3 az{2.0f * (q.x * q.z + q.w * q.y), 2.0f * (q.y * q.z - q.w * q.x), 1.0f - 2.0f * (q.x * q.x + q.y * q.y)};
    return {c.x + ax.x * lx + ay.x * ly + az.x * lz, c.y + ax.y * lx + ay.y * ly + az.y * lz,
            c.z + ax.z * lx + ay.z * ly + az.z * lz};
}

bool in_visibility_volumes(std::span<const Obb> volumes, Vec3 p) noexcept {
    if (volumes.empty()) return true;
    for (const Obb& box : volumes) {
        // The inverse rotation of the offset, as codecs::visibility_cells_at takes it.
        const Vec3 u{-box.rot.x, -box.rot.y, -box.rot.z}, v{p.x - box.pos.x, p.y - box.pos.y, p.z - box.pos.z};
        const Vec3 t{2.f * (u.y * v.z - u.z * v.y), 2.f * (u.z * v.x - u.x * v.z), 2.f * (u.x * v.y - u.y * v.x)};
        const Vec3 local{v.x + box.rot.w * t.x + (u.y * t.z - u.z * t.y), v.y + box.rot.w * t.y + (u.z * t.x - u.x * t.z),
                         v.z + box.rot.w * t.z + (u.x * t.y - u.y * t.x)};
        if (std::fabs(local.x) <= box.half.x && std::fabs(local.y) <= box.half.y && std::fabs(local.z) <= box.half.z) return true;
    }
    return false;
}

bool probe_in_fit_half(u32 ix, u32 iy, u32 iz) noexcept { return (ix / kHeldOutBlock + iy / kHeldOutBlock + iz / kHeldOutBlock) % 2 == 0; }

std::vector<u8> fit_half_mask(std::span<const VolumeSpec> volumes) {
    std::vector<u8> mask;
    for (const VolumeSpec& v : volumes)
        for (u32 z = 0; z < v.nz; ++z)
            for (u32 y = 0; y < v.ny; ++y)
                for (u32 x = 0; x < v.nx; ++x) mask.push_back(probe_in_fit_half(x, y, z) ? 1 : 0);
    return mask;
}

VolumeFitInput volume_fit_input(const VolumeSpec& v, std::span<const ProbeSums> sums, u32 samples) {
    const u64 n = sums.size();
    const f32 inv = 1.0f / static_cast<f32>(std::max(samples, 1u));
    const f32 dead_test_inv = 1.0f / static_cast<f32>(std::clamp(samples, 1u, kDeadTestRays));
    std::vector<Field> fields(n);
    std::vector<u8> live(n);
    for (u64 i = 0; i < n; ++i) {
        fields[i] = field_of(sums[i], inv);
        live[i] = sums[i].back * dead_test_inv > kDeadProbeBackFraction ? 0 : 1;
    }
    VolumeFitInput out;
    out.dead_filled = fill_dead(v, fields, live);
    out.irradiance.resize(n);
    out.dir_vis.resize(n);
    out.light_vis.resize(n);
    for (u64 i = 0; i < n; ++i) {
        f32 sh[9][3];
        for (int k = 0; k < 9; ++k)
            for (int c = 0; c < 3; ++c) sh[k][c] = fields[i].v[k * 3 + c];
        out.irradiance[i] = irradiance_from_sh9_sphere(sh);
        out.dir_vis[i] = fields[i].v[27];
        out.light_vis[i] = fields[i].v[28];
    }
    return out;
}

std::vector<u16> fit_volume_cpu(const VolumeFitInput& in, u32 threads) {
    const u64 n = in.irradiance.size();
    std::vector<u16> out(n * 16);
    const auto fit_range = [&](u64 first, u64 last) {
        for (u64 i = first; i < last; ++i) {
            const VolumeProbe probe = fit_volume_probe(in.irradiance[i]);
            for (int k = 0; k < 4; ++k)
                for (int c = 0; c < 3; ++c) out[(k * n + i) * 4 + c] = half(probe.c[c][k]);
        }
    };
    if (threads == 0) threads = std::max(1u, std::thread::hardware_concurrency());
    if (threads == 1 || n < 4096) {
        fit_range(0, n);
    } else {
        const u64 per = (n + threads - 1) / threads;
        std::vector<std::jthread> pool;
        for (u64 first = 0; first < n; first += per) pool.emplace_back(fit_range, first, std::min(n, first + per));
    }
    return out;
}

VolumeBake pack_volume(const VolumeSpec& v, const VolumeFitInput& in, std::span<const u16> fitted) {
    const u64 n = in.irradiance.size();
    VolumeBake out;
    out.index = v.index;
    out.dead_filled = in.dead_filled;
    out.samples.resize(n * 12);
    out.diffuse.resize(n * 3);
    for (u64 i = 0; i < n; ++i) {
        for (int c = 0; c < 3; ++c) {
            for (int k = 0; k < 4; ++k) out.samples[i * 12 + c * 4 + k] = fitted[(k * n + i) * 4 + c];
            out.diffuse[i * 3 + c] = half(kVolumeDiffusePerC0 * codecs::half_to_float(fitted[i * 4 + c]));
        }
    }
    // A volume without shadowbake bakes no shadow: its dirshadow holds 1 (arena's three) and its
    // lightshadow is the encoder's stub.
    out.dirshadow.assign(n, half(1.0f));
    if (v.shadow_bake) {
        out.lightshadow.resize(n);
        for (u64 i = 0; i < n; ++i) {
            out.dirshadow[i] = half(std::clamp(in.dir_vis[i], 0.0f, 1.0f));
            out.lightshadow[i] = half(std::clamp(in.light_vis[i], 0.0f, 1.0f));
        }
    }
    return out;
}

u32 pack_r11g11b10(f32 r, f32 g, f32 b) noexcept {
    return small_float(r, 6) | (small_float(g, 6) << 11) | (small_float(b, 5) << 22);
}

}  // namespace echo::bakes
