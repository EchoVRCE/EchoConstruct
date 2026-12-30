#include <echo/bakes/volume_gate.hpp>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>

#include <echo/bakes/gi_fit.hpp>
#include <echo/bakes/volume_bake.hpp>
#include <echo/codecs/bc_decode.hpp>

namespace echo::bakes {
namespace {

constexpr u32 kSetSize = 1024;
constexpr u64 kSetTexels = u64{kSetSize} * kSetSize;

Vec3 add(Vec3 a, Vec3 b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
Vec3 sub(Vec3 a, Vec3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
Vec3 scale(Vec3 a, f32 s) { return {a.x * s, a.y * s, a.z * s}; }
f32 dot3(Vec3 a, Vec3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
Vec3 unit(Vec3 a) {
    const f32 len = std::sqrt(dot3(a, a));
    return len > 0.0f ? scale(a, 1.0f / len) : a;
}
f32 luminance(const f32 rgb[3]) { return 0.2126f * rgb[0] + 0.7152f * rgb[1] + 0.0722f * rgb[2]; }

Vec3 transform_point(const Affine3x4& w, Vec3 p) {
    return {w.m[0][0] * p.x + w.m[0][1] * p.y + w.m[0][2] * p.z + w.m[0][3],
            w.m[1][0] * p.x + w.m[1][1] * p.y + w.m[1][2] * p.z + w.m[1][3],
            w.m[2][0] * p.x + w.m[2][1] * p.y + w.m[2][2] * p.z + w.m[2][3]};
}

// Normals transform by the inverse transpose; the cofactor matrix is that times det, so its sign
// is corrected and the length left to the final normalise.
struct NormalMatrix { f32 m[3][3]; };
NormalMatrix normal_matrix(const Affine3x4& w) {
    const auto& a = w.m;
    NormalMatrix n{};
    for (int r = 0; r < 3; ++r) {
        for (int c = 0; c < 3; ++c) {
            const int r1 = (r + 1) % 3, r2 = (r + 2) % 3, c1 = (c + 1) % 3, c2 = (c + 2) % 3;
            n.m[r][c] = a[r1][c1] * a[r2][c2] - a[r1][c2] * a[r2][c1];
        }
    }
    const f32 det = a[0][0] * n.m[0][0] + a[0][1] * n.m[0][1] + a[0][2] * n.m[0][2];
    if (det < 0.0f) {
        for (auto& row : n.m) for (f32& v : row) v = -v;
    }
    return n;
}
Vec3 transform_normal(const NormalMatrix& n, Vec3 v) {
    return {n.m[0][0] * v.x + n.m[0][1] * v.y + n.m[0][2] * v.z, n.m[1][0] * v.x + n.m[1][1] * v.y + n.m[1][2] * v.z,
            n.m[2][0] * v.x + n.m[2][1] * v.y + n.m[2][2] * v.z};
}

Vec2 texel_uv(u32 packed) {
    const f32 k = static_cast<f32>(kSetSize) / 65535.0f;
    return {static_cast<f32>(packed & 0xFFFFu) * k, static_cast<f32>(packed >> 16) * k};
}
f32 edge(Vec2 a, Vec2 b, Vec2 p) { return (b.x - a.x) * (p.y - a.y) - (b.y - a.y) * (p.x - a.x); }

void texel_irradiance(const RawLighting& raw, u32 set, u32 texel, Vec3 normal, f32 out[3]) {
    const u32 slices = raw.slices_per_set;
    f32 s[5][3]{};
    for (u32 k = 0; k < slices; ++k) {
        const u64 at = ((u64{set} * slices + k) * kSetTexels + texel) * 4;
        for (int c = 0; c < 3; ++c) s[k][c] = codecs::half_to_float(raw.gi[at + c]);
    }
    if (slices == 5) {
        for (int c = 0; c < 3; ++c) {
            const f32 taps[kGiTaps] = {s[0][c], s[1][c], s[2][c], s[3][c], s[4][c]};
            out[c] = gi5_evaluate(taps, {0.0f, 0.0f, 1.0f});
        }
        return;
    }
    const f32 four[4][3] = {{s[0][0], s[0][1], s[0][2]}, {s[1][0], s[1][1], s[1][2]},
                            {s[2][0], s[2][1], s[2][2]}, {s[3][0], s[3][1], s[3][2]}};
    const Texel4 t = gi4_from_slices(four);
    for (int c = 0; c < 3; ++c) out[c] = gi4_evaluate(t.dc[c], {t.dir[c][0], t.dir[c][1], t.dir[c][2]}, normal);
}

// One stored probe: its DC luminance and its luminance-weighted lobe (the game's per-channel
// direction, x = term 3, y = term 1, z = term 2, each in [-1, 1] of its channel's DC).
struct Probe {
    bool finite{}, in_range{};
    f32 luma{};
    Vec3 lobe{};
    bool usable() const { return finite && in_range; }
};

void append_probes(const std::vector<u16>& samples, std::vector<Probe>& out) {
    constexpr f32 kLumaWeights[3] = {0.2126f, 0.7152f, 0.0722f};
    for (std::size_t i = 0; i + 12 <= samples.size(); i += 12) {
        Probe p{true, true};
        f32 dc[3];
        Vec3 weighted{};
        for (int c = 0; c < 3; ++c) {
            f32 k[4];
            for (int t = 0; t < 4; ++t) {
                k[t] = codecs::half_to_float(samples[i + c * 4 + t]);
                p.finite = p.finite && std::isfinite(k[t]);
                p.in_range = p.in_range && (t == 0 ? k[t] >= 0.0f : k[t] >= -1e-3f && k[t] <= 1.001f);
            }
            dc[c] = k[0];
            const Vec3 d{2.0f * k[3] - 1.0f, 2.0f * k[1] - 1.0f, 2.0f * k[2] - 1.0f};
            weighted = add(weighted, scale(d, kLumaWeights[c] * k[0]));
        }
        if (p.usable()) {
            p.luma = luminance(dc);
            p.lobe = p.luma > 0.0f ? scale(weighted, 1.0f / p.luma) : Vec3{};
        }
        out.push_back(p);
    }
}

f32 quantile(std::vector<f32> v, double q) {
    if (v.empty()) return 0.0f;
    const std::size_t at = static_cast<std::size_t>(q * static_cast<double>(v.size() - 1));
    std::nth_element(v.begin(), v.begin() + static_cast<std::ptrdiff_t>(at), v.end());
    return v[at];
}

std::string stops(f32 v) {
    char text[32];
    std::snprintf(text, sizeof text, "%+.2f", v);
    return text;
}
std::string fixed(f32 v, int digits = 2) {
    char text[32];
    std::snprintf(text, sizeof text, "%.*f", digits, v);
    return text;
}

}  // namespace

std::vector<SurfaceSample> lightmap_surface_samples(const BakeInputs& in, const ChartPlan& plan, const RawLighting& raw) {
    std::vector<SurfaceSample> out;
    const u32 sets = raw.set_count;
    if (plan.instances.size() != in.instances.size() || (raw.slices_per_set != 4 && raw.slices_per_set != 5)
        || raw.gi.size() != u64{sets} * raw.slices_per_set * kSetTexels * 4 || raw.dir_occ.size() != u64{sets} * kSetTexels) {
        return out;
    }
    std::vector<u8> taken(u64{sets} * kSetTexels);
    for (std::size_t i = 0; i < in.instances.size(); ++i) {
        const BakeInstance& inst = in.instances[i];
        const InstanceChart& chart = plan.instances[i];
        if (chart.set < 0 || static_cast<u32>(chart.set) >= sets) continue;
        const u32 set = static_cast<u32>(chart.set);
        const NormalMatrix nm = normal_matrix(inst.world);
        for (u32 r = 0; r < inst.ref_count && r < chart.span_count; ++r) {
            if (u64{inst.first_ref} + r >= in.refs.size() || u64{chart.first_span} + r >= plan.spans.size()) break;
            const BakeMesh& mesh = in.meshes[in.refs[inst.first_ref + r].mesh];
            const MeshSpan& span = plan.spans[chart.first_span + r];
            // As build_gbuffer: a span that disagrees with its mesh is drawn unlit and not baked.
            if (span.count != mesh.vertex_count || u64{span.first} + span.count > plan.pool.size()) continue;
            if (mesh.normals.size() != mesh.positions.size()) continue;
            for (const MaterialRange& range : mesh.ranges) {
                for (u32 t = range.first_index; t + 2 < range.first_index + range.index_count && t + 2 < mesh.indices.size(); t += 3) {
                    const u32 v[3] = {mesh.indices[t], mesh.indices[t + 1], mesh.indices[t + 2]};
                    if (v[0] >= mesh.vertex_count || v[1] >= mesh.vertex_count || v[2] >= mesh.vertex_count) continue;
                    const Vec2 uv[3] = {texel_uv(plan.pool[span.first + v[0]]), texel_uv(plan.pool[span.first + v[1]]),
                                        texel_uv(plan.pool[span.first + v[2]])};
                    const f32 area = edge(uv[0], uv[1], uv[2]);
                    if (std::fabs(area) < 1e-9f) continue;
                    const f32 x0 = std::max(0.0f, std::floor(std::min({uv[0].x, uv[1].x, uv[2].x})));
                    const f32 x1 = std::min(static_cast<f32>(kSetSize), std::ceil(std::max({uv[0].x, uv[1].x, uv[2].x})));
                    const f32 y0 = std::max(0.0f, std::floor(std::min({uv[0].y, uv[1].y, uv[2].y})));
                    const f32 y1 = std::min(static_cast<f32>(kSetSize), std::ceil(std::max({uv[0].y, uv[1].y, uv[2].y})));
                    Vec3 p[3], n[3];
                    for (int k = 0; k < 3; ++k) {
                        p[k] = transform_point(inst.world, mesh.positions[v[k]]);
                        n[k] = transform_normal(nm, mesh.normals[v[k]]);
                    }
                    for (u32 y = static_cast<u32>(y0); y < static_cast<u32>(y1); ++y) {
                        for (u32 x = static_cast<u32>(x0); x < static_cast<u32>(x1); ++x) {
                            const Vec2 c{static_cast<f32>(x) + 0.5f, static_cast<f32>(y) + 0.5f};
                            const f32 b0 = edge(uv[1], uv[2], c) / area, b1 = edge(uv[2], uv[0], c) / area;
                            const f32 b2 = 1.0f - b0 - b1;
                            if (b0 < 0.0f || b1 < 0.0f || b2 < 0.0f) continue;
                            const u32 texel = y * kSetSize + x;
                            u8& seen = taken[u64{set} * kSetTexels + texel];
                            if (seen != 0) continue;
                            seen = 1;
                            SurfaceSample s;
                            s.position = add(add(scale(p[0], b0), scale(p[1], b1)), scale(p[2], b2));
                            s.normal = unit(add(add(scale(n[0], b0), scale(n[1], b1)), scale(n[2], b2)));
                            texel_irradiance(raw, set, texel, s.normal, s.irradiance);
                            if (luminance(s.irradiance) > 0.0f && std::isfinite(luminance(s.irradiance))) out.push_back(s);
                        }
                    }
                }
            }
        }
    }
    return out;
}

BakeInputs reference_inputs(const BakeInputs& in) {
    BakeInputs out = in;
    out.preset.volume_samples = kGateReferenceScale * std::max(in.preset.volume_samples, 1u);
    return out;
}

static std::atomic<bool> g_reference_check{false};
void set_volume_reference_check(bool on) noexcept { g_reference_check = on; }
bool volume_reference_check() noexcept { return g_reference_check; }

static bool has_layout(const BakeInputs& in, const RawVolumes& raw) {
    if (raw.volumes.size() != in.volumes.size()) return false;
    for (std::size_t v = 0; v < in.volumes.size(); ++v)
        if (raw.volumes[v].samples.size() != volume_probe_count(in.volumes[v]) * 12) return false;
    return true;
}

static std::string wrong_layout_text(const BakeInputs& in) {
    return in.volumes.empty() ? "the level has no volumes to bake" : "the baked block does not have the level's volume layout";
}

static void add_block_failures(u64 nonfinite, u64 negative, bool equals_stock, std::vector<std::string>& failures) {
    if (nonfinite > 0) failures.push_back(std::to_string(nonfinite) + " probes hold NaN or infinite values");
    if (negative > 0) failures.push_back(std::to_string(negative) + " probes hold negative or out-of-range light");
    if (equals_stock) failures.push_back("the block is the source level's stock volumes, which lit the removed world");
}

static bool any_lit_texel(const RawLighting& lightmaps) {
    for (std::size_t i = 0; i + 3 < lightmaps.gi.size(); i += 4)
        for (int c = 0; c < 3; ++c)
            if (codecs::half_to_float(lightmaps.gi[i + c]) > 0.0f) return true;
    return false;
}

std::vector<std::string> broken_volumes(const BakeInputs& in, const RawLighting& lightmaps, const RawVolumes& shipped) {
    if (in.volumes.empty() || !has_layout(in, shipped)) return {wrong_layout_text(in)};
    std::vector<Probe> probes;
    bool equals_stock = true;
    for (std::size_t v = 0; v < in.volumes.size(); ++v) {
        equals_stock = equals_stock && in.volumes[v].stock_samples == shipped.volumes[v].samples;
        append_probes(shipped.volumes[v].samples, probes);
    }
    u64 nonfinite = 0, negative = 0;
    bool black = true;
    for (const Probe& p : probes) {
        if (!p.finite) ++nonfinite;
        else if (!p.in_range) ++negative;
        else black = black && p.luma == 0.0f;
    }
    std::vector<std::string> failures;
    add_block_failures(nonfinite, negative, equals_stock, failures);
    if (failures.empty() && black && any_lit_texel(lightmaps)) failures.push_back("every probe is black, but the surfaces are lit");
    return failures;
}

VolumeGateReport check_volume_plausibility(const BakeInputs& in, const RawVolumes& shipped, const VolumeReference& ref) {
    VolumeGateReport r;
    const auto shaped = [&in](const RawVolumes& raw) { return has_layout(in, raw); };
    if (in.volumes.empty() || !shaped(shipped)) {
        r.failures.push_back(wrong_layout_text(in));
        return r;
    }
    if (!shaped(ref.half[0]) || !shaped(ref.half[1]) || !shaped(ref.repeat[0]) || !shaped(ref.repeat[1])) {
        r.failures.push_back("the reference bake does not have the level's volume layout");
        return r;
    }

    std::vector<Probe> ship, half[2], repeat[2];
    bool all_stock = true;
    for (std::size_t v = 0; v < in.volumes.size(); ++v) {
        r.dead_filled += shipped.volumes[v].dead_filled;
        all_stock = all_stock && in.volumes[v].stock_samples == shipped.volumes[v].samples;
        append_probes(shipped.volumes[v].samples, ship);
        for (int k = 0; k < 2; ++k) {
            append_probes(ref.half[k].volumes[v].samples, half[k]);
            append_probes(ref.repeat[k].volumes[v].samples, repeat[k]);
        }
    }
    r.equals_stock = all_stock;
    r.probes = ship.size();
    for (const Probe& p : ship) {
        if (!p.finite) ++r.nonfinite;
        else if (!p.in_range) ++r.negative;
    }

    // Compared: the probes every reference bake resolves. "Black" is kGateFloorStops under the
    // reference's median, so a zero probe reads that many stops off rather than minus infinity.
    const std::size_t count = ship.size();
    std::vector<u8> compared(count), lit(count);
    std::vector<f32> ref_luma(count), compared_luma;
    for (std::size_t i = 0; i < count; ++i) {
        if (!half[0][i].usable() || !half[1][i].usable() || !repeat[0][i].usable() || !repeat[1][i].usable()) continue;
        compared[i] = 1;
        ref_luma[i] = 0.5f * (half[0][i].luma + half[1][i].luma);
        compared_luma.push_back(ref_luma[i]);
    }
    r.compared = compared_luma.size();
    // Never under the smallest half-float, which storage cannot tell from zero: an unlit level's probes compare equal.
    const f32 black = std::max(quantile(compared_luma, 0.5) * std::exp2(-kGateFloorStops), 0x1p-24f);
    const auto ev = [black](f32 a, f32 b) { return std::log2(std::max(a, black) / std::max(b, black)); };
    const auto gap = [](Vec3 a, Vec3 b) { return std::sqrt(dot3(sub(a, b), sub(a, b))); };

    // Seed-to-seed splits, squared: the reference's halves and the preset's two repeats. Direction is
    // split only where the reference is not black.
    std::vector<f32> ref_ev2(count), preset_ev2(count), ref_dir2(count), preset_dir2(count);
    for (std::size_t i = 0; i < count; ++i) {
        if (!compared[i]) continue;
        const f32 e_ref = ev(half[0][i].luma, half[1][i].luma), e_preset = ev(repeat[0][i].luma, repeat[1][i].luma);
        ref_ev2[i] = e_ref * e_ref;
        preset_ev2[i] = e_preset * e_preset;
        if (ref_luma[i] < black) continue;
        lit[i] = 1;
        const f32 d_ref = gap(half[0][i].lobe, half[1][i].lobe), d_preset = gap(repeat[0][i].lobe, repeat[1][i].lobe);
        ref_dir2[i] = d_ref * d_ref;
        preset_dir2[i] = d_preset * d_preset;
    }

    // Noise differs from probe to probe (a probe that only sees the sky has none; one by a wall has
    // the most), so each probe's is pooled over its grid neighbours, kGateNoiseRadius each way in its
    // own volume. The halves' mean has half one half's variance, i.e. a quarter of a split's; one
    // preset seed has half a split's. The tolerance never falls under the storage's own resolution.
    std::vector<f32> tolerance_ev(count), tolerance_dir(count), ref_sigma_dir(count);
    std::vector<u8> varying(count);
    std::vector<f32> ref_sigma_ev_all, preset_sigma_ev_all;
    std::size_t first = 0;
    for (const VolumeSpec& spec : in.volumes) {
        const i64 nx = spec.nx, ny = spec.ny, nz = spec.nz;
        for (i64 z = 0; z < nz; ++z) {
            for (i64 y = 0; y < ny; ++y) {
                for (i64 x = 0; x < nx; ++x) {
                    const std::size_t i = first + static_cast<std::size_t>((z * ny + y) * nx + x);
                    if (!compared[i]) continue;
                    double sum[4]{};
                    u32 n_ev = 0, n_dir = 0;
                    for (i64 dz = std::max<i64>(z - kGateNoiseRadius, 0); dz <= std::min<i64>(z + kGateNoiseRadius, nz - 1); ++dz) {
                        for (i64 dy = std::max<i64>(y - kGateNoiseRadius, 0); dy <= std::min<i64>(y + kGateNoiseRadius, ny - 1); ++dy) {
                            for (i64 dx = std::max<i64>(x - kGateNoiseRadius, 0); dx <= std::min<i64>(x + kGateNoiseRadius, nx - 1); ++dx) {
                                const std::size_t k = first + static_cast<std::size_t>((dz * ny + dy) * nx + dx);
                                if (compared[k]) sum[0] += ref_ev2[k], sum[1] += preset_ev2[k], ++n_ev;
                                if (lit[k]) sum[2] += ref_dir2[k], sum[3] += preset_dir2[k], ++n_dir;
                            }
                        }
                    }
                    const f32 ref_ev = static_cast<f32>(std::sqrt(sum[0] / n_ev) / 2);
                    const f32 preset_ev = static_cast<f32>(std::sqrt(sum[1] / n_ev / 2));
                    const f32 noise_band = kGateAgree * std::hypot(ref_ev, preset_ev);
                    tolerance_ev[i] = std::max(noise_band, kGateStorageStops);
                    varying[i] = noise_band > kGateStorageStops ? 1 : 0;
                    ref_sigma_ev_all.push_back(ref_ev);
                    preset_sigma_ev_all.push_back(preset_ev);
                    if (n_dir == 0) continue;
                    ref_sigma_dir[i] = static_cast<f32>(std::sqrt(sum[2] / n_dir) / 2);
                    const f32 preset_dir = static_cast<f32>(std::sqrt(sum[3] / n_dir / 2));
                    tolerance_dir[i] = std::max(kGateAgree * std::hypot(ref_sigma_dir[i], preset_dir), kGateStorageLobe);
                }
            }
        }
        first += volume_probe_count(spec);
    }
    r.ref_sigma_ev = quantile(ref_sigma_ev_all, 0.5);
    r.preset_sigma_ev = quantile(preset_sigma_ev_all, 0.5);

    std::vector<f32> ev_error, ev_tolerance, lobe, dir_error, dir_tolerance;
    u64 ev_ok = 0, dir_ok = 0, varying_ok = 0;
    for (std::size_t i = 0; i < count; ++i) {
        if (!compared[i]) continue;
        const Probe& s = ship[i];
        // A probe that is not a usable value disagrees by the full floor, whatever the reference.
        const f32 e = s.usable() ? ev(s.luma, ref_luma[i]) : -kGateFloorStops;
        ev_error.push_back(e);
        ev_tolerance.push_back(tolerance_ev[i]);
        ev_ok += std::fabs(e) <= tolerance_ev[i] ? 1 : 0;
        if (varying[i]) {
            ++r.varying;
            varying_ok += std::fabs(e) <= tolerance_ev[i] ? 1 : 0;
        }
        if (!lit[i]) continue;
        const Vec3 ref_lobe = scale(add(scale(half[0][i].lobe, half[0][i].luma), scale(half[1][i].lobe, half[1][i].luma)),
                                    0.5f / ref_luma[i]);
        const f32 strength = std::sqrt(dot3(ref_lobe, ref_lobe));
        lobe.push_back(strength);
        // Direction is judged where the reference resolves one: a lobe above its own noise and the storage step.
        if (!(strength > std::max(kGateAgree * ref_sigma_dir[i], kGateStorageLobe))) continue;
        const f32 d = s.usable() ? gap(s.lobe, ref_lobe) : 2.0f;
        dir_error.push_back(d);
        dir_tolerance.push_back(tolerance_dir[i]);
        dir_ok += d <= tolerance_dir[i] ? 1 : 0;
    }
    r.ev_agree = static_cast<f32>(ev_ok) / static_cast<f32>(std::max<std::size_t>(ev_error.size(), 1));
    r.tolerance_ev = quantile(ev_tolerance, 0.5);
    r.varying_agree = static_cast<f32>(varying_ok) / static_cast<f32>(std::max<u64>(r.varying, 1));
    r.median_ev = quantile(ev_error, 0.5);
    r.p05_ev = quantile(ev_error, 0.05);
    r.p95_ev = quantile(ev_error, 0.95);
    r.median_lobe = quantile(lobe, 0.5);
    r.lobed = dir_error.size();
    r.dir_agree = static_cast<f32>(dir_ok) / static_cast<f32>(std::max<std::size_t>(dir_error.size(), 1));
    r.tolerance_dir = quantile(dir_tolerance, 0.5);
    r.median_dir = quantile(dir_error, 0.5);

    auto& f = r.failures;
    add_block_failures(r.nonfinite, r.negative, r.equals_stock, f);
    if (r.compared == 0) {
        f.push_back("the reference bake resolves none of the probes");
    } else {
        // Seeds that bake identical probes have converged below the storage step (a probe that sees only the
        // sky within its range integrates a smooth function of direction): their tolerance is that step.
        if (r.ev_agree < kGateMinAgreeing)
            f.push_back("only " + fixed(100.0f * r.ev_agree, 1) + " % of the probes match the reference bake's light within its noise (median tolerance "
                        + fixed(r.tolerance_ev, 3) + " stop; need 95 %; median error " + stops(r.median_ev) + ")");
        // A probe far from every surface reads the ambient to the storage step and agrees for free; where
        // sampling noise shows, the light varies and a transport defect would, so those must agree on their own.
        if (r.varying > 0 && r.varying_agree < kGateMinAgreeing)
            f.push_back("only " + fixed(100.0f * r.varying_agree, 1) + " % of the " + std::to_string(r.varying)
                        + " probes whose light varies with the seed match the reference bake within its noise (need 95 %)");
        if (r.lobed > 0 && r.dir_agree < kGateMinAgreeing)
            f.push_back("only " + fixed(100.0f * r.dir_agree, 1) + " % of the " + std::to_string(r.lobed)
                        + " probes with a directional lobe point it as the reference bake does (need 95 %)");
    }
    r.pass = f.empty();
    return r;
}

std::string volume_gate_summary(const VolumeGateReport& r) {
    std::string s = std::string(r.pass ? "PASS" : "FAIL") + ": " + std::to_string(r.probes) + " probes ("
                    + std::to_string(r.dead_filled) + " inside geometry, filled), " + std::to_string(r.compared)
                    + " compared (" + std::to_string(r.varying) + " varying, "
                    + fixed(100.0f * r.varying_agree, 1) + " % within); EV vs reference median " + stops(r.median_ev) + " (p5 " + stops(r.p05_ev) + ", p95 "
                    + stops(r.p95_ev) + "), " + fixed(100.0f * r.ev_agree, 1) + " % within tolerance (median " + fixed(r.tolerance_ev, 3) + ")"
                    + " (sigma ref " + fixed(r.ref_sigma_ev, 4) + ", preset " + fixed(r.preset_sigma_ev, 4) + "); lobe median "
                    + fixed(r.median_lobe, 3) + ", " + std::to_string(r.lobed) + " lobed, " + fixed(100.0f * r.dir_agree, 1)
                    + " % within tolerance (median " + fixed(r.tolerance_dir, 3) + ")" + " (median " + fixed(r.median_dir, 3) + "); nonfinite "
                    + std::to_string(r.nonfinite) + ", out of range " + std::to_string(r.negative)
                    + (r.equals_stock ? ", equals stock" : "");
    for (const std::string& why : r.failures) s += "\n  - " + why;
    return s;
}

}  // namespace echo::bakes
