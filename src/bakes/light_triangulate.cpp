#include <echo/bakes/light_triangulate.hpp>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <optional>
#include <map>
#include <numeric>
#include <thread>
#include <tuple>

#include <echo/bakes/gi_fit.hpp>
#include <echo/bakes/volume_bake.hpp>
#include <echo/codecs/bc_decode.hpp>

#include "level_bvh.hpp"

namespace echo::bakes {
namespace {

using namespace level_geometry;

constexpr f32 kLuma[3] = {0.2126f, 0.7152f, 0.0722f};
constexpr f32 kPi = 3.14159265f;
constexpr f32 kDegree = kPi / 180.f;

Vec3 operator/(Vec3 a, f32 s) { return {a.x / s, a.y / s, a.z / s}; }
Vec3 normalised(Vec3 v) {
    const f32 n = length(v);
    return n > 0.f ? v / n : Vec3{};
}
Vec3 moment_vector(const std::array<f32, 4>& m) { return {m[1], m[2], m[3]}; }
Vec3 luma_vector(const TriMoment& t) {
    Vec3 v{};
    for (int c = 0; c < 3; ++c) v = v + moment_vector(t.m[c]) * kLuma[c];
    return v;
}
f32 luma_dc(const TriMoment& t) { return kLuma[0] * t.m[0][0] + kLuma[1] * t.m[1][0] + kLuma[2] * t.m[2][0]; }

template <class F>
void parallel_for(std::size_t count, u32 threads, F&& body) {
    const u32 n = std::max(1u, std::min<u32>(threads, static_cast<u32>(std::max<std::size_t>(count, 1))));
    if (n == 1) {
        for (std::size_t i = 0; i < count; ++i) body(i);
        return;
    }
    std::vector<std::thread> pool;
    for (u32 t = 0; t < n; ++t)
        pool.emplace_back([&, t] {
            for (std::size_t i = t; i < count; i += n) body(i);
        });
    for (std::thread& th : pool) th.join();
}

f32 median_of(std::vector<f32> v) {
    if (v.empty()) return 0.f;
    const std::size_t mid = v.size() / 2;
    std::nth_element(v.begin(), v.begin() + static_cast<std::ptrdiff_t>(mid), v.end());
    return v[mid];
}
f32 quantile_of(std::vector<f32> v, f32 q) {
    if (v.empty()) return 0.f;
    const std::size_t at = std::min(v.size() - 1, static_cast<std::size_t>(q * static_cast<f32>(v.size())));
    std::nth_element(v.begin(), v.begin() + static_cast<std::ptrdiff_t>(at), v.end());
    return v[at];
}

// The linear moment of a unit clamped cosine arriving from `from`: what a source of irradiance 1 adds.
std::array<f32, 4> clamped_cosine_moment(Vec3 from) {
    const FitTables& t = fit_tables_sphere();
    std::array<f32, 4> m{};
    for (u32 j = 0; j < kFitNormals; ++j) {
        const f32 c = std::max(0.f, dot(t.normals[j], from));
        if (c == 0.f) continue;
        for (int k = 0; k < 4; ++k) m[k] += t.linear[k][j] * c;
    }
    return m;
}
void add_source(TriMoment& out, Vec3 from, Rgb irradiance) {
    const std::array<f32, 4> m = clamped_cosine_moment(from);
    const f32 e[3] = {irradiance.r, irradiance.g, irradiance.b};
    for (int c = 0; c < 3; ++c)
        for (int k = 0; k < 4; ++k) out.m[c][k] += e[c] * m[k];
}

TriMoment moment_of(const IrradianceSamples& s) {
    const FitTables& t = fit_tables_sphere();
    TriMoment out;
    for (int c = 0; c < 3; ++c)
        for (int k = 0; k < 4; ++k) {
            f32 sum = 0.f;
            for (u32 j = 0; j < kFitNormals; ++j) sum += t.linear[k][j] * s.e[j][c];
            out.m[c][k] = sum;
        }
    return out;
}
VolumeProbe probe_of(const std::array<u16, 12>& half) {
    VolumeProbe p{};
    for (int c = 0; c < 3; ++c)
        for (int k = 0; k < 4; ++k) p.c[c][k] = codecs::half_to_float(half[4 * c + k]);
    return p;
}

// Probes binned in kBin cells for "every probe within r of x".
class ProbeGrid {
public:
    static constexpr f32 kBin = 4.f;
    explicit ProbeGrid(std::span<const TriProbe> probes) {
        for (u32 i = 0; i < probes.size(); ++i) bins_[key(probes[i].pos)].push_back(i);
    }
    template <class F>
    void near(Vec3 x, f32 r, F&& visit) const {
        const auto [x0, y0, z0] = key({x.x - r, x.y - r, x.z - r});
        const auto [x1, y1, z1] = key({x.x + r, x.y + r, x.z + r});
        for (i32 a = x0; a <= x1; ++a)
            for (i32 b = y0; b <= y1; ++b)
                for (i32 c = z0; c <= z1; ++c) {
                    const auto it = bins_.find({a, b, c});
                    if (it == bins_.end()) continue;
                    for (u32 i : it->second) visit(i);
                }
    }
private:
    using Key = std::tuple<i32, i32, i32>;
    static Key key(Vec3 p) {
        return {static_cast<i32>(std::floor(p.x / kBin)), static_cast<i32>(std::floor(p.y / kBin)), static_cast<i32>(std::floor(p.z / kBin))};
    }
    std::map<Key, std::vector<u32>> bins_;
};

const char* route_name(LightRoute r) {
    switch (r) {
    case LightRoute::InGi: return "InGi";
    case LightRoute::RuntimeDirOcc: return "RuntimeDirOcc";
    case LightRoute::RuntimePunOcc: return "RuntimePunOcc";
    case LightRoute::RuntimeOnly: return "RuntimeOnly";
    case LightRoute::Ignored: return "Ignored";
    }
    return "?";
}

Rgb texture_mean(const BakeTexture& t) {
    if (t.rgba8.size() < 4) return {1, 1, 1};
    double sum[3] = {};
    const std::size_t texels = t.rgba8.size() / 4;
    for (std::size_t i = 0; i < texels; ++i)
        for (int c = 0; c < 3; ++c) {
            const f32 v = t.rgba8[4 * i + c] / 255.f;
            sum[c] += t.srgb ? std::pow(v, 2.2f) : v;
        }
    return {static_cast<f32>(sum[0] / texels), static_cast<f32>(sum[1] / texels), static_cast<f32>(sum[2] / texels)};
}

}  // namespace

Rgb emitter_radiance(const BakeInputs& in, const BakeMaterial& m) {
    Rgb e = m.emissive_factor;
    if (m.emissive_texture != kNoIndex && m.emissive_texture < in.textures.size()) {
        const Rgb t = texture_mean(in.textures[m.emissive_texture]);
        e = {e.r * t.r, e.g * t.g, e.b * t.b};
    }
    return e;
}

struct TriGeometry::Impl {
    Layout layout;
};

TriGeometry::TriGeometry(const BakeInputs& in) : impl_(std::make_unique<Impl>()) { impl_->layout = layout_of(in); }
TriGeometry::~TriGeometry() = default;

bool TriGeometry::visible(Vec3 from, Vec3 to) const {
    const Vec3 d = to - from;
    const f32 len = length(d);
    if (len <= 0.1f) return true;
    return !impl_->layout.bvh.closest(from, d / len, len - 0.05f).any;
}
f32 TriGeometry::free_distance(Vec3 from, Vec3 unit_dir, f32 t_max) const {
    const Hit h = impl_->layout.bvh.closest(from, unit_dir, t_max);
    return h.any ? h.t : t_max;
}
bool TriGeometry::clear(Vec3 p, f32 radius) const { return !impl_->layout.bvh.any_within(p, radius); }
std::size_t TriGeometry::triangles() const { return impl_->layout.bvh.size(); }

TriMoment probe_moment(const std::array<u16, 12>& half) noexcept { return moment_of(volume_samples(probe_of(half))); }

Result<std::vector<TriProbe>> stock_probes(const codecs::IrradianceVolumesData& d, u32 threads) {
    const auto count = [](f32 half, f32 step) {
        return step > 0.f ? static_cast<u32>(std::floor(2.f * (std::fabs(half) - 0.01f) / step)) + 1u : 0u;
    };
    std::vector<TriProbe> out;
    for (u32 v = 0; v < d.volumes.size(); ++v) {
        const codecs::IrradianceVolume& r = d.volumes[v];
        VolumeSpec spec;
        spec.box = Obb{r.center, r.rotation, r.half_extents};
        spec.nx = count(r.half_extents.x, r.xstep);
        spec.ny = count(r.half_extents.y, r.ystep);
        spec.nz = count(r.half_extents.z, r.zstep);
        const u64 first = r.sampleoffset / sizeof(codecs::IrradianceSample);
        if (u64{spec.nx} * spec.ny * spec.nz != r.samplecount || first + r.samplecount > d.samples.size()) {
            return std::vector<Diagnostic>{{Severity::Blocking, "TRI.VOLUME",
                                            "Irradiance volume " + std::to_string(v) + " does not match its grid or sample table.",
                                            "irradiance volume", std::nullopt}};
        }
        for (u64 i = 0; i < r.samplecount; ++i) {
            TriProbe p;
            const u32 ix = static_cast<u32>(i % spec.nx), iy = static_cast<u32>(i / spec.nx % spec.ny);
            const u32 iz = static_cast<u32>(i / (u64{spec.nx} * spec.ny));
            p.pos = volume_probe_position(spec, ix, iy, iz);
            const codecs::IrradianceSample& s = d.samples[first + i];
            for (int k = 0; k < 4; ++k) {
                p.half[k] = s.r[k];
                p.half[4 + k] = s.g[k];
                p.half[8 + k] = s.b[k];
            }
            p.volume = v;
            p.index = i;
            out.push_back(p);
        }
    }
    parallel_for(out.size(), threads, [&](std::size_t i) { out[i].moment = probe_moment(out[i].half); });
    return out;
}

std::vector<TriEmitter> emitter_lumps(const BakeInputs& in) {
    if (in.assignment.emissive.route == LightRoute::Ignored) return {};
    struct Sum { Rgb power{}; Vec3 weighted_pos{}, normal{}; f32 weight{}; };
    std::map<std::tuple<i32, i32, i32>, Sum> lumps;
    for (const BakeInstance& inst : in.instances) {
        if (inst.flags & kNoEmission) continue;
        for (u32 r = inst.first_ref; r < inst.first_ref + inst.ref_count && r < in.refs.size(); ++r) {
            if (in.refs[r].mesh >= in.meshes.size()) continue;
            const BakeMesh& mesh = in.meshes[in.refs[r].mesh];
            for (const MaterialRange& range : mesh.ranges) {
                if (range.material >= in.materials.size()) continue;
                Rgb e = emitter_radiance(in, in.materials[range.material]);
                if (inst.flags & kRuntimeSurface) {   // as the bake emits it: its luminance, in grey
                    const f32 y = 0.2126f * e.r + 0.7152f * e.g + 0.0722f * e.b;
                    e = {y, y, y};
                }
                if (!(e.r + e.g + e.b > 0.f)) continue;
                const u32 end = std::min<u32>(range.first_index + range.index_count, static_cast<u32>(mesh.indices.size()));
                for (u32 i = range.first_index; i + 2 < end; i += 3) {
                    const u32 i0 = mesh.indices[i], i1 = mesh.indices[i + 1], i2 = mesh.indices[i + 2];
                    if (i0 >= mesh.positions.size() || i1 >= mesh.positions.size() || i2 >= mesh.positions.size()) continue;
                    const Vec3 a = transform_point(inst.world, mesh.positions[i0]);
                    const Vec3 b = transform_point(inst.world, mesh.positions[i1]);
                    const Vec3 c = transform_point(inst.world, mesh.positions[i2]);
                    const Vec3 n2 = cross(b - a, c - a);
                    const f32 area = 0.5f * length(n2);
                    if (!(area > 0.f)) continue;
                    Vec3 normal = n2 / (2.f * area);
                    if (mesh.normals.size() == mesh.positions.size()) {
                        const Vec3 shading = transform_normal(inst.world, mesh.normals[i0] + mesh.normals[i1] + mesh.normals[i2]);
                        if (dot(shading, normal) < 0.f) normal = normal * -1.f;
                    }
                    const Vec3 centroid = (a + b + c) / 3.f;
                    Sum& s = lumps[{static_cast<i32>(std::floor(centroid.x)), static_cast<i32>(std::floor(centroid.y)),
                                    static_cast<i32>(std::floor(centroid.z))}];
                    s.power = {s.power.r + e.r * area, s.power.g + e.g * area, s.power.b + e.b * area};
                    const f32 w = area * (kLuma[0] * e.r + kLuma[1] * e.g + kLuma[2] * e.b);
                    s.weighted_pos = s.weighted_pos + centroid * w;
                    s.weight += w;
                    s.normal = s.normal + normal * area;
                }
            }
        }
    }
    std::vector<TriEmitter> out;
    out.reserve(lumps.size());
    for (const auto& [key, s] : lumps) {
        if (!(s.weight > 0.f)) continue;
        out.push_back({s.weighted_pos / s.weight, s.normal, s.power});
    }
    return out;
}

TriPrediction predict_known(const BakeInputs& in, std::span<const TriEmitter> emitters, std::span<const TriProbe> probes,
                            const TriGeometry& geometry, u32 threads) {
    TriPrediction out;
    out.lights.resize(probes.size());
    out.emitters.resize(probes.size());
    std::vector<const BakeLight*> direct;
    for (const BakeLight& l : in.lights)
        if (l.rule.route == LightRoute::InGi && l.intensity > 0.f) direct.push_back(&l);
    parallel_for(probes.size(), threads, [&](std::size_t i) {
        const Vec3 p = probes[i].pos;
        for (const BakeLight* l : direct) {
            const Rgb e{l->colour.r * l->intensity, l->colour.g * l->intensity, l->colour.b * l->intensity};
            if (l->kind == LightKind::Directional) {
                const Vec3 from = l->direction * -1.f;
                if (geometry.free_distance(p, from, 1.0e4f) >= 1.0e4f) add_source(out.lights[i], from, e);
                continue;
            }
            const f32 f = punctual_factor(*l, p);
            if (!(f > 0.f) || !geometry.visible(p, l->position)) continue;
            add_source(out.lights[i], normalised(l->position - p), {e.r * f, e.g * f, e.b * f});
        }
        for (const TriEmitter& em : emitters) {
            const Vec3 to = em.pos - p;
            const f32 d = length(to);
            if (!(d > 0.f) || d > kTriMaxReach) continue;
            const Vec3 from = to / d;
            const f32 normal_length = length(em.normal);
            // An area-weighted normal much shorter than the area is a closed or two-sided lump: half facing.
            const f32 facing = normal_length > 0.f ? std::max(0.f, -dot(from, em.normal / normal_length)) : 0.5f;
            if (!(facing > 0.f)) continue;
            const Vec3 lip = normal_length > 0.f ? em.pos + em.normal * (0.05f / normal_length) : em.pos;
            if (!geometry.visible(p, lip)) continue;
            const f32 g = facing / std::max(d * d, 0.25f);
            add_source(out.emitters[i], from, {em.power.r * g, em.power.g * g, em.power.b * g});
        }
    });
    return out;
}

TriResult triangulate(std::span<const TriProbe> probes, const TriPrediction& known, const TriGeometry& geometry, u32 threads) {
    TriResult result;
    TriCalibration& cal = result.cal;
    const std::size_t n = probes.size();

    std::vector<u8> usable(n);
    std::vector<f32> dcs;
    for (std::size_t i = 0; i < n; ++i) {
        const f32 dc = luma_dc(probes[i].moment);
        usable[i] = dc > 1e-6f && std::isfinite(dc);
        if (usable[i]) dcs.push_back(dc);
    }
    cal.probes = static_cast<u32>(dcs.size());
    cal.median_dc = median_of(dcs);

    // Robust fit of S = k_light L + k_emitter E on the luminance vectors (Huber IRLS). No constant term: a
    // per-volume offset soaks up part of any strong missing light and bends every residual toward it.
    std::vector<Vec3> S(n), L(n), E(n);
    for (std::size_t i = 0; i < n; ++i) {
        S[i] = luma_vector(probes[i].moment);
        L[i] = luma_vector(known.lights[i]);
        E[i] = luma_vector(known.emitters[i]);
    }
    f32 kl = 0.f, ke = 0.f;
    for (int iteration = 0; iteration < 8; ++iteration) {
        std::vector<f32> norms;
        for (std::size_t i = 0; i < n; ++i)
            if (usable[i]) norms.push_back(length(S[i] - L[i] * kl - E[i] * ke));
        const f32 scale = std::max(1.4826f * median_of(norms), 1e-12f);
        double ll = 0, le = 0, ee = 0, ls = 0, es = 0;
        for (std::size_t i = 0; i < n; ++i) {
            if (!usable[i]) continue;
            const f32 r = length(S[i] - L[i] * kl - E[i] * ke);
            const double w = r > 1.5f * scale ? 1.5f * scale / r : 1.0;
            ll += w * dot(L[i], L[i]);
            le += w * dot(L[i], E[i]);
            ee += w * dot(E[i], E[i]);
            ls += w * dot(L[i], S[i]);
            es += w * dot(E[i], S[i]);
        }
        const double det = ll * ee - le * le;
        const bool joint = ll > 0 && ee > 0 && det > 1e-9 * ll * ee;
        if (joint) {
            kl = static_cast<f32>((ls * ee - es * le) / det);
            ke = static_cast<f32>((es * ll - ls * le) / det);
        }
        if (!joint || kl < 0.f || ke < 0.f) {
            // One column alone, the other held at 0, whichever explains more.
            const f32 kl_alone = ll > 0 ? static_cast<f32>(std::max(0.0, ls / ll)) : 0.f;
            const f32 ke_alone = ee > 0 ? static_cast<f32>(std::max(0.0, es / ee)) : 0.f;
            const bool light_wins = kl_alone * ls >= ke_alone * es;
            kl = light_wins ? kl_alone : 0.f;
            ke = light_wins ? 0.f : ke_alone;
        }
    }
    cal.k_light = kl;
    cal.k_emitter = ke;

    std::vector<TriMoment> residual(n);
    for (std::size_t i = 0; i < n; ++i)
        for (int c = 0; c < 3; ++c)
            for (int k = 0; k < 4; ++k)
                residual[i].m[c][k] = probes[i].moment.m[c][k] - kl * known.lights[i].m[c][k] - ke * known.emitters[i].m[c][k];

    std::vector<Vec3> ray(n);
    std::vector<u8> votes(n);
    for (std::size_t i = 0; i < n; ++i) {
        if (!usable[i]) continue;
        const Vec3 r = luma_vector(residual[i]);
        const f32 len = length(r);
        votes[i] = len >= kTriMinDirectional * luma_dc(probes[i].moment) && len >= kTriAbsFloor * cal.median_dc;
        ray[i] = normalised(r);
        cal.voting += votes[i];
    }

    // Vote: every voting probe's ray, to its first hit or kTriMaxReach, marks each grid cell it crosses once.
    Vec3 lo{1e30f, 1e30f, 1e30f}, hi{-1e30f, -1e30f, -1e30f};
    for (std::size_t i = 0; i < n; ++i) {
        lo = vmin(lo, probes[i].pos);
        hi = vmax(hi, probes[i].pos);
    }
    if (cal.voting == 0) return result;
    lo = lo - Vec3{4, 4, 4};
    hi = hi + Vec3{4, 4, 4};
    const Vec3 extent = hi - lo;
    f32 cell = kTriCell;
    while ((extent.x / cell + 1) * (extent.y / cell + 1) * (extent.z / cell + 1) > 64.0e6f) cell *= 1.25f;
    const i32 gx = static_cast<i32>(extent.x / cell) + 1, gy = static_cast<i32>(extent.y / cell) + 1, gz = static_cast<i32>(extent.z / cell) + 1;
    const auto cell_of = [&](Vec3 p, i32& x, i32& y, i32& z) {
        x = static_cast<i32>((p.x - lo.x) / cell), y = static_cast<i32>((p.y - lo.y) / cell), z = static_cast<i32>((p.z - lo.z) / cell);
        return x >= 0 && y >= 0 && z >= 0 && x < gx && y < gy && z < gz;
    };
    const auto flat = [&](i32 x, i32 y, i32 z) { return (static_cast<std::size_t>(z) * gy + y) * gx + x; };
    std::vector<f32> reach(n);
    parallel_for(n, threads, [&](std::size_t i) {
        if (votes[i]) reach[i] = geometry.free_distance(probes[i].pos, ray[i], kTriMaxReach);
    });
    std::vector<f32> grid(static_cast<std::size_t>(gx) * gy * gz);
    for (std::size_t i = 0; i < n; ++i) {
        if (!votes[i]) continue;
        std::size_t last = SIZE_MAX;
        for (f32 t = 0.25f; t <= reach[i]; t += 0.5f * cell) {
            i32 x, y, z;
            if (!cell_of(probes[i].pos + ray[i] * t, x, y, z)) break;
            const std::size_t at = flat(x, y, z);
            if (at != last) grid[at] += 1.f;
            last = at;
        }
    }
    // 3x3x3 box sum, separable.
    std::vector<f32> blurred(grid.size());
    const auto box = [&](const std::vector<f32>& from, std::vector<f32>& to, i32 dx, i32 dy, i32 dz) {
        for (i32 z = 0; z < gz; ++z)
            for (i32 y = 0; y < gy; ++y)
                for (i32 x = 0; x < gx; ++x) {
                    f32 s = from[flat(x, y, z)];
                    if (x - dx >= 0 && y - dy >= 0 && z - dz >= 0) s += from[flat(x - dx, y - dy, z - dz)];
                    if (x + dx < gx && y + dy < gy && z + dz < gz) s += from[flat(x + dx, y + dy, z + dz)];
                    to[flat(x, y, z)] = s;
                }
    };
    box(grid, blurred, 1, 0, 0);
    box(blurred, grid, 0, 1, 0);
    box(grid, blurred, 0, 0, 1);
    struct Peak { f32 value; Vec3 pos; };
    std::vector<Peak> peaks;
    for (i32 z = 1; z + 1 < gz; ++z)
        for (i32 y = 1; y + 1 < gy; ++y)
            for (i32 x = 1; x + 1 < gx; ++x) {
                const std::size_t at = flat(x, y, z);
                const f32 v = blurred[at];
                if (v < static_cast<f32>(kTriMinSupport)) continue;
                bool best = true;
                for (i32 c = -1; c <= 1 && best; ++c)
                    for (i32 b = -1; b <= 1 && best; ++b)
                        for (i32 a = -1; a <= 1 && best; ++a) {
                            const std::size_t other = flat(x + a, y + b, z + c);
                            if (other != at && (blurred[other] > v || (blurred[other] == v && other < at))) best = false;
                        }
                if (best) peaks.push_back({v, {lo.x + (x + 0.5f) * cell, lo.y + (y + 0.5f) * cell, lo.z + (z + 0.5f) * cell}});
            }
    std::sort(peaks.begin(), peaks.end(), [](const Peak& a, const Peak& b) {
        return a.value != b.value ? a.value > b.value : std::tie(a.pos.x, a.pos.y, a.pos.z) < std::tie(b.pos.x, b.pos.y, b.pos.z);
    });
    std::vector<Vec3> hypotheses;
    for (const Peak& p : peaks) {
        if (hypotheses.size() >= kTriMaxHypotheses) break;
        const bool taken = std::any_of(hypotheses.begin(), hypotheses.end(), [&](Vec3 h) { return length(h - p.pos) < kTriMergeDist; });
        if (!taken) hypotheses.push_back(p.pos);
    }

    // Refine each hypothesis to the least-squares meeting point of the rays that support it, then score it.
    const ProbeGrid index(probes);
    const f32 unit_moment = length(moment_vector(clamped_cosine_moment({0, 1, 0})));
    std::vector<std::optional<TriCandidate>> scored(hypotheses.size());
    parallel_for(hypotheses.size(), threads, [&](std::size_t h) {
        Vec3 x = hypotheses[h];
        std::vector<u32> support;
        const auto gather = [&] {
            support.clear();
            index.near(x, kTriMaxReach, [&](u32 i) {
                if (!votes[i]) return;
                const Vec3 to = x - probes[i].pos;
                const f32 d = length(to);
                if (d < 0.25f || d > kTriMaxReach) return;
                const f32 tolerance = std::max(kTriAngleDeg * kDegree, std::atan(kTriMissM / d));
                if (dot(ray[i], to / d) < std::cos(tolerance)) return;
                if (geometry.visible(probes[i].pos, x)) support.push_back(i);
            });
        };
        for (int iteration = 0; iteration < 4; ++iteration) {
            gather();
            if (support.size() < 3) return;
            f32 a[3][3] = {}, b[3] = {};
            for (u32 i : support) {
                const Vec3 r = ray[i], p = probes[i].pos;
                const f32 rv[3] = {r.x, r.y, r.z}, pv[3] = {p.x, p.y, p.z};
                // A ray's angular error grows into position with distance: near probes weigh more.
                const f32 w = 1.f / std::max(1.f, dot(x - p, x - p));
                for (int row = 0; row < 3; ++row)
                    for (int col = 0; col < 3; ++col) {
                        const f32 m = w * ((row == col ? 1.f : 0.f) - rv[row] * rv[col]);
                        a[row][col] += m;
                        b[row] += m * pv[col];
                    }
            }
            const f32 det = a[0][0] * (a[1][1] * a[2][2] - a[1][2] * a[2][1]) - a[0][1] * (a[1][0] * a[2][2] - a[1][2] * a[2][0])
                            + a[0][2] * (a[1][0] * a[2][1] - a[1][1] * a[2][0]);
            const f32 trace = a[0][0] + a[1][1] + a[2][2];
            if (!(std::fabs(det) > 1e-4f * trace * trace * trace)) break;   // the rays are near parallel
            const auto solve = [&](int column) {
                f32 m[3][3];
                for (int row = 0; row < 3; ++row)
                    for (int col = 0; col < 3; ++col) m[row][col] = col == column ? b[row] : a[row][col];
                return (m[0][0] * (m[1][1] * m[2][2] - m[1][2] * m[2][1]) - m[0][1] * (m[1][0] * m[2][2] - m[1][2] * m[2][0])
                        + m[0][2] * (m[1][0] * m[2][1] - m[1][1] * m[2][0])) / det;
            };
            const Vec3 next{solve(0), solve(1), solve(2)};
            if (length(next - hypotheses[h]) > 3.f) return;   // the refinement ran off its peak
            const bool settled = length(next - x) < 0.01f;
            x = next;
            if (settled) break;
        }
        gather();
        std::sort(support.begin(), support.end());
        // Near-field intensity: the nearest visible probes' residual along the direction to x, times d^2. Rays
        // that only cross x by chance carry residual of any sign there, so their median stays near zero.
        struct Seen { f32 d; u32 i; };
        std::vector<Seen> seen;
        for (const f32 radius : {4.f, 8.f, 16.f}) {
            seen.clear();
            index.near(x, radius, [&](u32 i) {
                const f32 d = length(x - probes[i].pos);
                if (usable[i] && d >= 0.5f && d <= radius && geometry.visible(probes[i].pos, x)) seen.push_back({d, i});
            });
            if (seen.size() >= kTriNearProbes) break;
        }
        if (seen.size() < kTriMinSupport) return;
        std::sort(seen.begin(), seen.end(), [](const Seen& a, const Seen& b) { return a.d != b.d ? a.d < b.d : a.i < b.i; });
        seen.resize(std::min<std::size_t>(seen.size(), kTriNearProbes));
        f32 stock_intensity[3];
        for (int c = 0; c < 3; ++c) {
            std::vector<f32> v;
            for (const Seen& s : seen) v.push_back(dot(moment_vector(residual[s.i].m[c]), normalised(x - probes[s.i].pos)) * s.d * s.d / unit_moment);
            stock_intensity[c] = median_of(std::move(v));
        }
        const f32 luminance = kLuma[0] * stock_intensity[0] + kLuma[1] * stock_intensity[1] + kLuma[2] * stock_intensity[2];
        if (!(luminance > 0.f)) return;

        // The probes where a light this bright would dominate the residual; the candidate holds when their rays meet it.
        TriCandidate cand;
        cand.pos = x;
        const f32 floor = kTriAbsFloor * cal.median_dc;
        const f32 reach_d = std::min(kTriMaxReach, std::sqrt(luminance * unit_moment / std::max(floor, 1e-12f)));
        // Two passes: the supporting probes set the light's range (stock lights stop at theirs), then every
        // visible probe inside it where the light would dominate counts as reachable.
        const auto would_vote = [&](u32 i, f32 d) {
            const f32 predicted = luminance * unit_moment / (d * d);
            return usable[i] && d >= 0.25f && predicted >= floor && predicted >= kTriExpectShare * luma_dc(probes[i].moment);
        };
        std::vector<f32> distance, angle;
        for (u32 i : support) {
            const f32 d = length(x - probes[i].pos);
            if (d > reach_d || !would_vote(i, d)) continue;
            distance.push_back(d);
            angle.push_back(std::acos(std::clamp(dot(ray[i], (x - probes[i].pos) / d), -1.f, 1.f)) / kDegree);
        }
        cand.support = static_cast<u32>(distance.size());
        if (cand.support == 0) return;
        cand.range = std::max(2.f, quantile_of(distance, 0.9f));
        cand.support = static_cast<u32>(std::count_if(distance.begin(), distance.end(), [&](f32 d) { return d <= cand.range; }));
        index.near(x, cand.range, [&](u32 i) {
            const f32 d = length(x - probes[i].pos);
            if (d > cand.range || !would_vote(i, d)) return;
            cand.reachable += std::binary_search(support.begin(), support.end(), i) || geometry.visible(probes[i].pos, x);
        });
        cand.median_angle_deg = median_of(angle);
        const f32 k = kl > 0.f ? kl : 1.f;
        const f32 e[3] = {std::max(0.f, stock_intensity[0] / k), std::max(0.f, stock_intensity[1] / k), std::max(0.f, stock_intensity[2] / k)};
        cand.intensity = std::max({e[0], e[1], e[2]});
        cand.colour = Rgb{e[0] / cand.intensity, e[1] / cand.intensity, e[2] / cand.intensity};
        cand.agreement = static_cast<f32>(cand.support) / static_cast<f32>(std::max(1u, cand.reachable));
        cand.clear = geometry.clear(x, 0.1f);
        cand.above = cand.support >= kTriMinSupport && cand.agreement >= kTriMinAgreement && cand.clear;
        scored[h] = cand;
    });

    std::vector<TriCandidate> all;
    for (const std::optional<TriCandidate>& c : scored)
        if (c) all.push_back(*c);
    std::sort(all.begin(), all.end(), [](const TriCandidate& a, const TriCandidate& b) {
        if (a.above != b.above) return a.above;
        if (a.support != b.support) return a.support > b.support;
        return std::tie(a.pos.x, a.pos.y, a.pos.z) < std::tie(b.pos.x, b.pos.y, b.pos.z);
    });
    for (const TriCandidate& c : all) {
        const bool merged = std::any_of(result.candidates.begin(), result.candidates.end(),
                                        [&](const TriCandidate& kept) { return length(kept.pos - c.pos) < kTriMergeDist; });
        if (!merged) result.candidates.push_back(c);
    }
    // R2-1 linking: candidates closer than kTriLinkDist share a group, numbered in output order.
    std::vector<u32> parent(result.candidates.size());
    std::iota(parent.begin(), parent.end(), 0u);
    const auto root = [&](u32 i) {
        while (parent[i] != i) i = parent[i] = parent[parent[i]];
        return i;
    };
    for (u32 i = 0; i < result.candidates.size(); ++i)
        for (u32 j = 0; j < i; ++j)
            if (length(result.candidates[i].pos - result.candidates[j].pos) < kTriLinkDist) parent[root(i)] = root(j);
    std::map<u32, u32> group_of;
    for (u32 i = 0; i < result.candidates.size(); ++i) {
        const auto [it, added] = group_of.emplace(root(i), static_cast<u32>(group_of.size()));
        result.candidates[i].group = it->second;
    }
    return result;
}

void tag_candidates(TriResult& result, std::span<const BakeLight> lights, std::span<const TriEmitter> emitters) {
    for (TriCandidate& c : result.candidates) {
        f32 best = kTriTagDist;
        const BakeLight* light = nullptr;
        for (const BakeLight& l : lights) {
            if (l.kind == LightKind::Directional) continue;
            const f32 d = length(l.position - c.pos);
            if (d < best) best = d, light = &l;
        }
        if (light) {
            c.tag = "light " + std::to_string(light->row) + " " + route_name(light->rule.route);
            continue;
        }
        const bool emitter = std::any_of(emitters.begin(), emitters.end(), [&](const TriEmitter& e) { return length(e.pos - c.pos) < kTriTagDist; });
        c.tag = emitter ? "emitter" : "missing";
    }
}

TriCube decode_cube(const codecs::ProbeCubeBlocks& blocks, Vec3 capture_position) {
    constexpr u32 kSize = 256;
    constexpr std::size_t kMip0Bytes = (kSize / 4) * (kSize / 4) * 16;
    TriCube cube;
    cube.pos = capture_position;
    std::vector<f32> all;
    for (int f = 0; f < 6; ++f) {
        if (blocks.faces[f].size() < kMip0Bytes) continue;
        const std::vector<u16> rgba = codecs::decode_bc6h_uf16(std::span<const u8>(blocks.faces[f]).first(kMip0Bytes), kSize, kSize);
        cube.luma[f].resize(kSize * kSize);
        for (u32 t = 0; t < kSize * kSize; ++t) {
            cube.luma[f][t] = kLuma[0] * codecs::half_to_float(rgba[4 * t]) + kLuma[1] * codecs::half_to_float(rgba[4 * t + 1])
                              + kLuma[2] * codecs::half_to_float(rgba[4 * t + 2]);
        }
        all.insert(all.end(), cube.luma[f].begin(), cube.luma[f].end());
    }
    cube.median = median_of(std::move(all));
    return cube;
}

f32 cube_luma(const TriCube& cube, Vec3 d) noexcept {
    const f32 ax = std::fabs(d.x), ay = std::fabs(d.y), az = std::fabs(d.z);
    int face;
    f32 s, t, major;
    if (ax >= ay && ax >= az) face = d.x > 0 ? 0 : 1, s = d.x > 0 ? -d.z : d.z, t = -d.y, major = ax;
    else if (ay >= az) face = d.y > 0 ? 2 : 3, s = d.x, t = d.y > 0 ? d.z : -d.z, major = ay;
    else face = d.z > 0 ? 4 : 5, s = d.z > 0 ? d.x : -d.x, t = -d.y, major = az;
    const std::vector<f32>& texels = cube.luma[face];
    if (texels.empty() || !(major > 0.f)) return 0.f;
    const i32 x = std::clamp(static_cast<i32>((s / major + 1.f) * 0.5f * 256.f), 0, 255);
    const i32 y = std::clamp(static_cast<i32>((t / major + 1.f) * 0.5f * 256.f), 0, 255);
    return texels[static_cast<std::size_t>(y) * 256 + x];
}

void cross_check_cubes(TriResult& result, std::span<const TriCube> cubes, const TriGeometry& geometry) {
    for (TriCandidate& c : result.candidates) {
        for (const TriCube& cube : cubes) {
            const Vec3 to = c.pos - cube.pos;
            const f32 d = length(to);
            if (!(d > 0.f) || d > kTriMaxReach || !geometry.visible(cube.pos, c.pos)) continue;
            ++c.cubes_seen;
            const Vec3 w = to / d;
            const Vec3 helper = std::fabs(w.y) < 0.9f ? Vec3{0, 1, 0} : Vec3{1, 0, 0};
            const Vec3 u = normalised(cross(w, helper)), v = cross(w, u);
            f32 brightest = cube_luma(cube, w);
            for (const f32 ring : {1.5f, 3.f})
                for (int k = 0; k < 8; ++k) {
                    const f32 phi = k * kPi / 4.f, off = std::tan(ring * kDegree);
                    brightest = std::max(brightest, cube_luma(cube, normalised(w + u * (off * std::cos(phi)) + v * (off * std::sin(phi)))));
                }
            if (brightest >= 4.f * cube.median && cube.median > 0.f) ++c.cubes_bright;
        }
    }
}

void plant_light(std::vector<TriProbe>& probes, const BakeLight& light, const TriGeometry& geometry, u32 threads) {
    const std::array<Vec3, kFitNormals>& normals = fit_normals_sphere();
    parallel_for(probes.size(), threads, [&](std::size_t i) {
        TriProbe& p = probes[i];
        const f32 f = punctual_factor(light, p.pos);
        if (!(f > 0.f) || !geometry.visible(p.pos, light.position)) return;
        const Vec3 from = normalised(light.position - p.pos);
        IrradianceSamples s = volume_samples(probe_of(p.half));
        const f32 e[3] = {light.colour.r * light.intensity * f, light.colour.g * light.intensity * f, light.colour.b * light.intensity * f};
        for (u32 j = 0; j < kFitNormals; ++j) {
            const f32 c = std::max(0.f, dot(normals[j], from));
            for (int ch = 0; ch < 3; ++ch) s.e[j][ch] += e[ch] * c;
        }
        const VolumeProbe fitted = fit_volume_probe(s);
        for (int ch = 0; ch < 3; ++ch)
            for (int k = 0; k < 4; ++k) p.half[4 * ch + k] = codecs::float_to_half(fitted.c[ch][k]);
        p.moment = probe_moment(p.half);
    });
}

}  // namespace echo::bakes
