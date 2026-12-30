// The fit pass on the DxrBaker (BAKE design 4.3.4, BK5c) and the whole lightmap bake: per set, the
// G-buffer, the visibility and GI tiles into one accumulator run, then cs_fit_texels and one readback
// of the fitted bytes into RawLighting.

#include "dxr_internal.hpp"
#include "bake_watch.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <map>
#include <optional>
#include <thread>
#include <vector>

#include <echo/bakes/bake.hpp>
#include <echo/bakes/gi_fit.hpp>
#include <echo/bakes/lightmap_merge.hpp>
#include <echo/codecs/bc_decode.hpp>

#include "bake_fit_samples_cs.h"
#include "gi_filter.hpp"
#include "bake_fit_texels_cs.h"

namespace echo::render::bake {
namespace {

// Root parameter indices of FIT_RS and FIT_SAMPLES_RS (bake_fit.hlsl).
enum FitRoot : UINT { kFitConstants = 0, kFitTables, kFitTexels, kFitAccum, kFitGi, kFitVis };
enum FitSamplesRoot : UINT { kFsConstants = 0, kFsTables, kFsSamples, kFsGi };

struct FitConstants { u32 texel_count; u32 five; f32 inv_samples; u32 texel_first; };
static_assert(sizeof(FitConstants) == 16);

constexpr u64 kSetTexels = u64{kSetSize} * kSetSize;
constexpr u32 kSamplesStride = bakes::kFitNormals * 3 + 3;   // bake_fit.hlsl kSamplesStride
// The GPU preempts compute only between dispatches, so a fit runs as short slices, one submission each.
constexpr u64 kFitSliceTexels = 65536;

bool texel_light_log_on() {
    static const bool on = [] {
        std::size_t n = 0;
        return getenv_s(&n, nullptr, 0, "ECHO_BAKE_TEXEL_LIGHTS") == 0 && n != 0;
    }();
    return on;
}

// ECHO_BAKE_TEXEL_LIGHTS: for each new instance charted in `set`, the PunOcc light StrongestPunctual picks at its
// texels, the visibility the set stored there, and every light that reaches them by distance and cone alone.
void log_new_instance_texel_lights(const bakes::BakeInputs& in, std::span<const TlasRow> rows,
                                   std::span<const gpu::Texel> texels, std::span<const u8> buried, const bakes::RawLighting& out,
                                   u32 set) {
    struct Pick { u32 texels{}; u64 pun_occ_sum{}; };
    struct Reach { u32 nearby{}, texels{}; f32 max_contribution{}, min_distance{1e30f}, max_cos_axis{-2.f}; };
    struct Owner {
        u32 texels{}, unreached{}; u64 unreached_pun_occ{}; std::map<u32, Pick> picks; std::map<u32, Reach> reach;
        double gi_sum{}; Vec3 lo{1e30f, 1e30f, 1e30f}, hi{-1e30f, -1e30f, -1e30f};
        double neighbour_gi_sum{}; u32 neighbours{};
        u32 buried{}, zero_normal{}, inward{}; Vec3 pos_sum{};
    };
    // The fitted irradiance's luminance at a texel: the DC slice of a 4-slice set, the taps' mean of a 5-slice one.
    const bool five = out.set_slices[set] == 5;
    const u16* gi = out.gi.data() + u64{set} * out.slices_per_set * kSetTexels * 4;
    const auto gi_luma = [&](u64 t) {
        const u32 taps = five ? 5u : 1u;
        double sum = 0.0;
        for (u32 s = 0; s < taps; ++s) {
            const u16* c = gi + (u64{s} * kSetTexels + t) * 4;
            sum += 0.2126 * codecs::half_to_float(c[0]) + 0.7152 * codecs::half_to_float(c[1]) + 0.0722 * codecs::half_to_float(c[2]);
        }
        return sum / taps;
    };
    std::map<u32, Owner> owners;
    for (u64 t = 0; t < texels.size(); ++t) {
        const gpu::Texel& x = texels[t];
        if (x.instance == bakes::kNoIndex || x.instance >= rows.size()) continue;
        const u32 owner = rows[x.instance].instance;
        if ((in.instances[owner].flags & bakes::kNewInstance) == 0) continue;
        Owner& o = owners[owner];
        ++o.texels;
        const Vec3 p{x.pos[0], x.pos[1], x.pos[2]}, n{x.nrm[0], x.nrm[1], x.nrm[2]};
        o.gi_sum += gi_luma(t);
        o.buried += t < buried.size() && buried[t] != 0 ? 1u : 0u;
        o.zero_normal += n.x == 0.f && n.y == 0.f && n.z == 0.f ? 1u : 0u;
        o.pos_sum = {o.pos_sum.x + p.x, o.pos_sum.y + p.y, o.pos_sum.z + p.z};
        o.lo = {std::min(o.lo.x, p.x), std::min(o.lo.y, p.y), std::min(o.lo.z, p.z)};
        o.hi = {std::max(o.hi.x, p.x), std::max(o.hi.y, p.y), std::max(o.hi.z, p.z)};
        const u8 stored = out.pun_occ[u64{set} * kSetTexels + t];
        f32 best = 0.f;
        u32 best_light = bakes::kNoIndex;
        for (u32 i = 0; i < in.lights.size(); ++i) {
            const bakes::BakeLight& l = in.lights[i];
            if (l.kind == bakes::LightKind::Directional) continue;
            const f32 dx = l.position.x - p.x, dy = l.position.y - p.y, dz = l.position.z - p.z;
            const f32 d2 = dx * dx + dy * dy + dz * dz;
            if (d2 > (l.range + 4.f) * (l.range + 4.f)) continue;
            Reach& r = o.reach[i];
            ++r.nearby;
            r.min_distance = std::min(r.min_distance, std::sqrt(d2));
            if (l.kind == bakes::LightKind::Spot) {
                const f32 axial = dx * l.direction.x + dy * l.direction.y + dz * l.direction.z;
                r.max_cos_axis = std::max(r.max_cos_axis, -axial / std::max(std::sqrt(d2), 1e-6f));
            }
            if (d2 > l.range * l.range || bakes::punctual_factor(l, p) <= 0.f) continue;
            ++r.texels;
            bakes::BakeLight channelled = l;
            channelled.rule.route = bakes::LightRoute::RuntimePunOcc;
            r.max_contribution = std::max(r.max_contribution, bakes::punocc_contribution(channelled, p, n));
            if (l.rule.route == bakes::LightRoute::Ignored || !bakes::punocc_channel(l)) continue;
            const f32 c = bakes::punocc_contribution(l, p, n);
            if (c > best) best = c, best_light = i;
        }
        if (best_light == bakes::kNoIndex) {
            ++o.unreached;
            o.unreached_pun_occ += stored;
        } else {
            Pick& pick = o.picks[best_light];
            ++pick.texels;
            pick.pun_occ_sum += stored;
        }
    }
    // Normals that face the owner's texel centroid: on a closed, roughly convex part, a share near 1 is a mesh lit from inside.
    for (u64 t = 0; t < texels.size(); ++t) {
        const gpu::Texel& x = texels[t];
        if (x.instance == bakes::kNoIndex || x.instance >= rows.size()) continue;
        const auto found = owners.find(rows[x.instance].instance);
        if (found == owners.end()) continue;
        Owner& o = found->second;
        const f32 k = 1.f / static_cast<f32>(o.texels);
        const Vec3 c{o.pos_sum.x * k, o.pos_sum.y * k, o.pos_sum.z * k};
        if (x.nrm[0] * (x.pos[0] - c.x) + x.nrm[1] * (x.pos[1] - c.y) + x.nrm[2] * (x.pos[2] - c.z) < 0.f) ++o.inward;
    }
    // The set's charted texels of other instances within 2 m of each new instance's texels, for comparison.
    constexpr f32 kNeighbourReach = 2.f;
    for (u64 t = 0; t < texels.size() && !owners.empty(); ++t) {
        const gpu::Texel& x = texels[t];
        if (x.instance == bakes::kNoIndex || x.instance >= rows.size()) continue;
        if ((in.instances[rows[x.instance].instance].flags & bakes::kNewInstance) != 0) continue;
        for (auto& [owner, o] : owners) {
            if (x.pos[0] < o.lo.x - kNeighbourReach || x.pos[0] > o.hi.x + kNeighbourReach || x.pos[1] < o.lo.y - kNeighbourReach
                || x.pos[1] > o.hi.y + kNeighbourReach || x.pos[2] < o.lo.z - kNeighbourReach || x.pos[2] > o.hi.z + kNeighbourReach)
                continue;
            o.neighbour_gi_sum += gi_luma(t);
            ++o.neighbours;
        }
    }
    for (const auto& [owner, o] : owners) {
        const bakes::BakeInstance& inst = in.instances[owner];
        bake_log("TEXEL_LIGHTS set %u instance %u actor %llx model %llx light_mask %04x flags %x: %u texels, %u reached by no "
                 "PunOcc light (mean stored %.1f)",
                 set, owner, static_cast<unsigned long long>(inst.actor), static_cast<unsigned long long>(inst.model),
                 inst.light_mask, inst.flags, o.texels, o.unreached, o.unreached ? double(o.unreached_pun_occ) / o.unreached : 0.0);
        bake_log("TEXEL_LIGHTS   gi: mean luminance %.4f over its texels in (%.2f %.2f %.2f)..(%.2f %.2f %.2f); %.4f over %u "
                 "texels of other instances within %.0f m; %u buried, %u with no normal, %u facing its centroid",
                 o.gi_sum / o.texels, o.lo.x, o.lo.y, o.lo.z, o.hi.x, o.hi.y, o.hi.z,
                 o.neighbours ? o.neighbour_gi_sum / o.neighbours : 0.0, o.neighbours, kNeighbourReach, o.buried, o.zero_normal, o.inward);
        for (const auto& [light, pick] : o.picks)
            bake_log("TEXEL_LIGHTS   picks light %u on %u texels, mean stored PunOcc %.1f", light, pick.texels,
                     double(pick.pun_occ_sum) / pick.texels);
        for (const auto& [light, r] : o.reach) {
            const bakes::BakeLight& l = in.lights[light];
            bake_log("TEXEL_LIGHTS   near: light %u kind %u route %u channel %d flags %x usage %x mask %04x baked %d at "
                     "(%.2f %.2f %.2f) dir (%.3f %.3f %.3f) range %.2f fade %.2f atten %.2f offset %.3f/%.3f cone %.4f/%.4f "
                     "falloff %.2f: %u texels near (min distance %.2f, max cos to axis %.3f), %u reached, max contribution %.4g",
                     light, static_cast<u32>(l.kind), static_cast<u32>(l.rule.route), bakes::punocc_channel(l) ? 1 : 0, l.flags,
                     l.usage, l.light_mask, l.baked ? 1 : 0, l.position.x, l.position.y, l.position.z, l.direction.x,
                     l.direction.y, l.direction.z, l.range, l.fade_range, l.atten_exponent, l.offset_start, l.offset_dist,
                     l.cone_cos_outer, l.cone_cos_inner, l.spot_falloff, r.nearby, r.min_distance, r.max_cos_axis, r.texels,
                     r.max_contribution);
        }
    }
}

// bakes::FitTables in bake_fit.hlsl's kTab* order.
std::vector<f32> flat_tables(const bakes::FitTables& t) {
    std::vector<f32> out;
    for (const Vec3& n : t.normals) out.insert(out.end(), {n.x, n.y, n.z});
    out.insert(out.end(), &t.linear[0][0], &t.linear[0][0] + 4 * bakes::kFitNormals);
    out.insert(out.end(), t.r_table.r.begin(), t.r_table.r.end());
    out.push_back(t.r_table.max_ratio);
    out.insert(out.end(), &t.taps[0][0], &t.taps[0][0] + bakes::kFitNormals * bakes::kGiTaps);
    out.insert(out.end(), &t.gram[0][0], &t.gram[0][0] + bakes::kGiTaps * bakes::kGiTaps);
    out.insert(out.end(), t.sh_band_scale, t.sh_band_scale + 3);
    return out;
}

HRESULT create_pipeline(ID3D12Device5* d, const void* cs, std::size_t bytes, Com<ID3D12RootSignature>& rs,
                        Com<ID3D12PipelineState>& pso) {
    HRESULT hr = d->CreateRootSignature(0, cs, bytes, IID_PPV_ARGS(rs.put()));
    D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};
    desc.pRootSignature = rs.get();
    desc.CS = {cs, bytes};
    if (SUCCEEDED(hr)) hr = dx::create_pipeline(d, "bake-fit", &desc, IID_PPV_ARGS(pso.put()));
    return hr;
}

// Pipelines and the constant tables, once per baker.
Status prepare_fit(ID3D12Device5* d, FitState& f) {
    if (f.tables.resource) return {};
    HRESULT hr = create_pipeline(d, kBakeFitTexelsCs, sizeof kBakeFitTexelsCs, f.rs, f.pso);
    if (SUCCEEDED(hr)) hr = create_pipeline(d, kBakeFitSamplesCs, sizeof kBakeFitSamplesCs, f.samples_rs, f.samples_pso);
    const std::vector<f32> tables = flat_tables(bakes::fit_tables()), sphere = flat_tables(bakes::fit_tables_sphere());
    Buffer uploaded;
    for (const auto& [data, dst] : {std::pair{&tables, &uploaded}, std::pair{&sphere, &f.sphere_tables}}) {
        if (SUCCEEDED(hr))
            hr = make_buffer(d, D3D12_HEAP_TYPE_UPLOAD, data->size() * sizeof(f32), D3D12_RESOURCE_FLAG_NONE,
                             D3D12_RESOURCE_STATE_GENERIC_READ, *dst);
        if (SUCCEEDED(hr)) hr = write_upload(*dst, data->data(), data->size() * sizeof(f32));
    }
    if (FAILED(hr)) return Status({failure("Creating the lightmap fit pipeline", hr)});
    f.tables = std::move(uploaded);   // last: a present table means the pipelines are ready
    return {};
}

// Output buffers for `texels` texels of `slices` GI slices, and a readback that holds both.
HRESULT ensure_outputs(ID3D12Device5* d, FitState& f, u64 texels, u32 slices) {
    const u64 gi_bytes = texels * slices * 8, vis_bytes = texels * 8;
    HRESULT hr = ensure_buffer(d, D3D12_HEAP_TYPE_DEFAULT, gi_bytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                               D3D12_RESOURCE_STATE_COMMON, f.gi);
    if (SUCCEEDED(hr))
        hr = ensure_buffer(d, D3D12_HEAP_TYPE_DEFAULT, vis_bytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                           D3D12_RESOURCE_STATE_COMMON, f.vis);
    if (SUCCEEDED(hr))
        hr = ensure_buffer(d, D3D12_HEAP_TYPE_READBACK, gi_bytes + vis_bytes, D3D12_RESOURCE_FLAG_NONE,
                           D3D12_RESOURCE_STATE_COPY_DEST, f.readback);
    return hr;
}

// `record_slice(list, texel_first, texels, last)` records one slice's dispatch; texels are independent, so
// the slicing does not change a byte.
template <class RecordSlice>
Status run_sliced(Queue& queue, u64 count, RecordSlice&& record_slice) {
    u64 pending[kTilesInFlight]{};
    u32 slot = 0;
    for (u64 first = 0; first < count; first += kFitSliceTexels, slot = (slot + 1) % kTilesInFlight) {
        if (pending[slot] != 0)
            if (Status done = queue.wait(pending[slot]); !done.ok()) return done;
        const u64 texels = std::min(kFitSliceTexels, count - first);
        if (const HRESULT hr = queue.begin(slot); FAILED(hr)) return Status({failure("Recording the fit", hr)});
        record_slice(queue.list.get(), static_cast<u32>(first), texels, first + texels == count);
        Result<u64> sent = queue.submit();
        if (!sent.ok()) return Status(diags(sent.diagnostics()));
        pending[slot] = sent.value();
    }
    return queue.wait(queue.value);
}

Diagnostic bake_cancelled() { return {Severity::Blocking, "BAKE.CANCELLED", "The bake was cancelled.", {}, {}}; }

u64 gi_offset(u32 set, u32 slices) { return u64{set} * slices * kSetTexels * 4; }   // in u16

// Every output of each fill texel becomes the mean of its bordering chart texels (DxrBaker::Impl::point_fills).
void fill_point_texels(const std::vector<PointFill>& fills, u32 set, u32 slices, bakes::RawLighting& out) {
    const u64 base = u64{set} * kSetTexels;
    u16* gi = out.gi.data() + gi_offset(set, out.slices_per_set);
    const auto mean_u8 = [](std::vector<u8>& plane, u64 stride, const PointFill& fill, u64 base_texel) {
        for (u64 c = 0; c < stride; ++c) {
            u32 sum = 0;
            for (const u32 from : fill.from) sum += plane[(base_texel + from) * stride + c];
            plane[(base_texel + fill.texel) * stride + c] = static_cast<u8>((sum + fill.from.size() / 2) / fill.from.size());
        }
    };
    for (const PointFill& fill : fills) {
        for (u32 slice = 0; slice < slices; ++slice) {
            u16* plane = gi + u64{slice} * kSetTexels * 4;
            for (u32 c = 0; c < 4; ++c) {
                f32 sum = 0.f;
                for (const u32 from : fill.from) sum += codecs::half_to_float(plane[u64{from} * 4 + c]);
                plane[u64{fill.texel} * 4 + c] = codecs::float_to_half(sum / static_cast<f32>(fill.from.size()));
            }
        }
        mean_u8(out.ao0, 2, fill, base);
        mean_u8(out.ao1, 2, fill, base);
        mean_u8(out.dir_occ, 1, fill, base);
        mean_u8(out.pun_occ, 1, fill, base);
    }
}

bool charted(const gpu::Texel& t) { return t.instance != bakes::kNoIndex; }
bool surface_texel(const gpu::Texel& t) { return charted(t) && t.world_size > 0.f; }

// The rows of a set split over half the cores: the user keeps using the PC while a bake runs.
template <typename RowFn>
void for_rows(RowFn&& row_fn) {
    const u32 workers = std::max(1u, std::thread::hardware_concurrency() / 2);
    std::vector<std::thread> pool;
    pool.reserve(workers);
    for (u32 w = 0; w < workers; ++w)
        pool.emplace_back([&row_fn, w, workers] {
            for (u32 y = w; y < kSetSize; y += workers) row_fn(y);
        });
    for (std::thread& t : pool) t.join();
}

// Pads every chart by kGutterTexels rings, each ring texel the mean of its filled 8-neighbours, in
// every output: stock's bakes carry the same padding, so a bilinear read at a chart edge stays lit.
// Final's denoise of the fitted GI: a Gaussian over each surface texel's own chart, cut where the
// instance changes, the normal turns or the surface jumps (UV neighbours far apart in the world), so
// light never bleeds between charts or across geometry. The fitted slices are linear in radiance.
//
// What it removes is the fit's own representation noise as much as the sampling's: the 5-tap NNLS
// drops a tap between texels of near-equal irradiance, which reads as a black strip in one slice.
// Filtering the GI sums before the fit cannot reach that, so this runs on the fitted slices.
//
// It stops, as the emitter filter does, where the filtered emitter share steps by more than kSmoothNoiseStops
// sigmas of the two texels' filtered noise: an emitter's sharp edge survives, while a tap swap (which moves
// the slices, not the GI sums) is still smoothed. Without that guide (no filter ran) it is ungated.
void smooth_gi(std::span<const gpu::Texel> texels, u32 set, u32 slices, u32 radius, std::span<const f32> emitter_lum,
               std::span<const f32> emitter_variance, f32 stops_scale, bakes::RawLighting& out) {
    constexpr f32 kMinNormalCos = 0.9f;
    const f32 kStops2 = kSmoothNoiseStops * kSmoothNoiseStops * stops_scale * stops_scale;
    const bool guided = emitter_lum.size() == kSetTexels && emitter_variance.size() == kSetTexels;
    const i32 r = static_cast<i32>(radius), size = static_cast<i32>(kSetSize);
    const f32 sigma = 0.5f * static_cast<f32>(radius);
    u16* gi = out.gi.data() + gi_offset(set, out.slices_per_set);
    const u64 values = u64{slices} * kSetTexels * 4;
    std::vector<f32> src(values);
    parallel_spans(values, [&](u64 begin, u64 end) {
        for (u64 i = begin; i < end; ++i) src[i] = codecs::half_to_float(gi[i]);
    });
    for_rows([&](u32 y) {
        struct Tap { u32 texel; f32 weight; };
        std::vector<Tap> taps;
        taps.reserve(static_cast<std::size_t>((2 * r + 1) * (2 * r + 1)));
        for (i32 x = 0; x < size; ++x) {
            const u32 centre = y * kSetSize + static_cast<u32>(x);
            const gpu::Texel& c = texels[centre];
            if (!surface_texel(c)) continue;
            taps.clear();
            f32 total = 0.f;
            for (i32 dy = -r; dy <= r; ++dy) {
                const i32 ny = static_cast<i32>(y) + dy;
                if (ny < 0 || ny >= size) continue;
                for (i32 dx = -r; dx <= r; ++dx) {
                    const i32 nx = x + dx;
                    if (nx < 0 || nx >= size) continue;
                    const u32 q = static_cast<u32>(ny * size + nx);
                    const gpu::Texel& t = texels[q];
                    if (!surface_texel(t) || t.instance != c.instance) continue;
                    if (c.nrm[0] * t.nrm[0] + c.nrm[1] * t.nrm[1] + c.nrm[2] * t.nrm[2] < kMinNormalCos) continue;
                    const f32 d2 = static_cast<f32>(dx * dx + dy * dy);
                    const f32 reach = (std::sqrt(d2) + 1.f) * 2.f * std::max(c.world_size, t.world_size);
                    const f32 px = c.pos[0] - t.pos[0], py = c.pos[1] - t.pos[1], pz = c.pos[2] - t.pos[2];
                    if (px * px + py * py + pz * pz > reach * reach) continue;
                    f32 w = std::exp(-d2 / (2.f * sigma * sigma));
                    if (guided) {
                        const f32 dl = emitter_lum[q] - emitter_lum[centre];
                        const f32 noise = std::max(kStops2 * (emitter_variance[q] + emitter_variance[centre]),
                                                   std::numeric_limits<f32>::min());
                        w *= std::exp(-dl * dl / noise);
                    }
                    taps.push_back({q, w});
                    total += w;
                }
            }
            for (u32 slice = 0; slice < slices; ++slice) {
                const u64 plane = u64{slice} * kSetTexels * 4;
                for (u32 ch = 0; ch < 4; ++ch) {
                    f32 sum = 0.f;
                    for (const Tap& tap : taps) sum += src[plane + u64{tap.texel} * 4 + ch] * tap.weight;
                    gi[plane + u64{centre} * 4 + ch] = codecs::float_to_half(sum / total);
                }
            }
        }
    });
}

// The set's fitted slices through stitch_seams.
void stitch_fitted(std::span<const gpu::Texel> texels, u32 set, u32 slices, bakes::RawLighting& out) {
    u16* gi = out.gi.data() + gi_offset(set, out.slices_per_set);
    std::vector<f32> values(u64{slices} * kSetTexels * 4);
    parallel_spans(values.size(), [&](u64 begin, u64 end) {
        for (u64 i = begin; i < end; ++i) values[i] = codecs::half_to_float(gi[i]);
    });
    stitch_seams(texels, kSetSize, values, slices);
    parallel_spans(values.size(), [&](u64 begin, u64 end) {
        for (u64 i = begin; i < end; ++i) gi[i] = codecs::float_to_half(values[i]);
    });
}

void dilate_gutters(std::span<const gpu::Texel> texels, u32 set, u32 slices, bakes::RawLighting& out) {
    constexpr u32 kGutterTexels = 2;
    const i32 size = static_cast<i32>(kSetSize);
    u16* gi = out.gi.data() + gi_offset(set, out.slices_per_set);
    const u64 base = u64{set} * kSetTexels;
    std::vector<bool> filled(kSetTexels);
    std::vector<u32> owner(kSetTexels, bakes::kNoIndex);   // the TLAS row a filled texel's value came from
    for (u64 t = 0; t < kSetTexels; ++t) {
        filled[t] = charted(texels[t]);
        if (filled[t]) owner[t] = texels[t].instance;
    }
    struct Ring { u32 texel; std::vector<u32> from; u32 owner; };
    const auto mean_u8 = [&](std::vector<u8>& plane, u64 stride, const Ring& fill) {
        for (u64 c = 0; c < stride; ++c) {
            u32 sum = 0;
            for (const u32 from : fill.from) sum += plane[(base + from) * stride + c];
            plane[(base + fill.texel) * stride + c] = static_cast<u8>((sum + fill.from.size() / 2) / fill.from.size());
        }
    };
    struct Filled { u32 texel, owner; };
    std::vector<std::vector<Filled>> ring_rows(kSetSize);
    for (u32 ring = 0; ring < kGutterTexels; ++ring) {
        for_rows([&](u32 row) {
            const i32 y = static_cast<i32>(row);
            std::vector<Filled>& done = ring_rows[row];
            done.clear();
            Ring fill{0, {}, bakes::kNoIndex};
            for (i32 x = 0; x < size; ++x) {
                const u32 t = static_cast<u32>(y * size + x);
                if (filled[t]) continue;
                fill.texel = t;
                fill.from.clear();
                for (i32 dy = -1; dy <= 1; ++dy) {
                    for (i32 dx = -1; dx <= 1; ++dx) {
                        const i32 nx = x + dx, ny = y + dy;
                        if ((dx != 0 || dy != 0) && nx >= 0 && ny >= 0 && nx < size && ny < size && filled[ny * size + nx])
                            fill.from.push_back(static_cast<u32>(ny * size + nx));
                    }
                }
                if (fill.from.empty()) continue;
                // One chart's light only, the one most neighbours carry: a bilinear read at a chart's edge then
                // never takes in the light of an unrelated chart packed beside it.
                u32 best = bakes::kNoIndex;
                std::ptrdiff_t best_count = 0;
                for (const u32 from : fill.from) {
                    const std::ptrdiff_t count = std::count_if(fill.from.begin(), fill.from.end(), [&](u32 q) { return owner[q] == owner[from]; });
                    if (count > best_count || (count == best_count && owner[from] < best)) best = owner[from], best_count = count;
                }
                std::erase_if(fill.from, [&](u32 q) { return owner[q] != best; });
                fill.owner = best;
                for (u32 slice = 0; slice < slices; ++slice) {
                    u16* plane = gi + u64{slice} * kSetTexels * 4;
                    for (u32 c = 0; c < 4; ++c) {
                        f32 sum = 0.f;
                        for (const u32 from : fill.from) sum += codecs::half_to_float(plane[u64{from} * 4 + c]);
                        plane[u64{fill.texel} * 4 + c] = codecs::float_to_half(sum / static_cast<f32>(fill.from.size()));
                    }
                }
                mean_u8(out.ao0, 2, fill);
                mean_u8(out.ao1, 2, fill);
                mean_u8(out.dir_occ, 1, fill);
                mean_u8(out.pun_occ, 1, fill);
                done.push_back({t, best});
            }
        });
        // Marked after the whole ring, so each ring reads only the rings inside it.
        for (const std::vector<Filled>& done : ring_rows) {
            for (const Filled& f : done) {
                filled[f.texel] = true;
                owner[f.texel] = f.owner;
            }
        }
    }
}

void copy_base_texel(const bakes::RawLighting& base, bakes::RawLighting& out, u32 set, u64 t) {
    const u32 slices = out.set_slices[set];
    for (u32 slice = 0; slice < slices; ++slice) {
        const u16* from = base.gi.data() + gi_offset(set, base.slices_per_set) + (u64{slice} * kSetTexels + t) * 4;
        std::copy_n(from, 4, out.gi.data() + gi_offset(set, out.slices_per_set) + (u64{slice} * kSetTexels + t) * 4);
    }
    const u64 at = u64{set} * kSetTexels + t;
    out.ao0[at * 2] = base.ao0[at * 2];
    out.ao0[at * 2 + 1] = base.ao0[at * 2 + 1];
    out.ao1[at * 2] = base.ao1[at * 2];
    out.ao1[at * 2 + 1] = base.ao1[at * 2 + 1];
    out.dir_occ[at] = base.dir_occ[at];
    out.pun_occ[at] = base.pun_occ[at];
}

void copy_base_set(const bakes::RawLighting& base, bakes::RawLighting& out, u32 set) {
    for (u32 slice = 0; slice < out.set_slices[set]; ++slice) {
        std::copy_n(base.gi.data() + gi_offset(set, base.slices_per_set) + u64{slice} * kSetTexels * 4, kSetTexels * 4,
                    out.gi.data() + gi_offset(set, out.slices_per_set) + u64{slice} * kSetTexels * 4);
    }
    const u64 at = u64{set} * kSetTexels;
    std::copy_n(base.ao0.data() + at * 2, kSetTexels * 2, out.ao0.data() + at * 2);
    std::copy_n(base.ao1.data() + at * 2, kSetTexels * 2, out.ao1.data() + at * 2);
    std::copy_n(base.dir_occ.data() + at, kSetTexels, out.dir_occ.data() + at);
    std::copy_n(base.pun_occ.data() + at, kSetTexels, out.pun_occ.data() + at);
}

// Texels within `rings` (Chebyshev) of a set texel: the gutters dilate_gutters fills from those charts.
std::vector<u8> grow(std::vector<u8> mask, u32 rings) {
    std::vector<u8> next(mask.size());
    for (u32 ring = 0; ring < rings; ++ring) {
        for (u32 y = 0; y < kSetSize; ++y) {
            for (u32 x = 0; x < kSetSize; ++x) {
                u8 any = 0;
                for (u32 yy = y == 0 ? 0 : y - 1; yy <= std::min(y + 1, kSetSize - 1) && !any; ++yy)
                    for (u32 xx = x == 0 ? 0 : x - 1; xx <= std::min(x + 1, kSetSize - 1) && !any; ++xx)
                        any = mask[u64{yy} * kSetSize + xx];
                next[u64{y} * kSetSize + x] = any;
            }
        }
        mask.swap(next);
    }
    return mask;
}

// A set no chart uses: the bytes the fit gives a texel with no light and no samples.
void fill_uncharted(bakes::RawLighting& out, u32 set, bool five) {
    const u32 slices = five ? 5 : 4;
    for (u32 slice = 0; slice < slices; ++slice) {
        const u16 value = five || slice == 0 ? 0 : 0x3800;   // 4-slice direction slices: 0.5
        u16* p = out.gi.data() + gi_offset(set, out.slices_per_set) + u64{slice} * kSetTexels * 4;
        for (u64 t = 0; t < kSetTexels; ++t, p += 4) {
            p[0] = p[1] = p[2] = value;
            p[3] = 0x3C00;
        }
    }
    const std::vector<gpu::Accum> empty(kSetTexels);
    pack_visibility(empty, set, out);
}

// The texels of statics keeping their stock bake (`pinned`) take the stock page's values. A block holding no
// other static's texel takes the stock block whole, gutters too, and, on a page at a set's own size, is marked so
// the encode keeps its bytes.
u64 put_stock_texels(const bakes::StockLayout::Page& stock, u32 set, const u32* owners, std::span<const u8> pinned,
                     bakes::RawLighting& out) {
    constexpr u32 kBlocksPerRow = kSetSize / 4;
    const auto texel = [](u32 bx, u32 by, u32 i) { return u64{by * 4 + i / 4} * kSetSize + bx * 4 + i % 4; };
    u64 whole = 0;
    bakes::StockBlock decoded;
    for (u32 by = 0; by < kBlocksPerRow; ++by) {
        for (u32 bx = 0; bx < kBlocksPerRow; ++bx) {
            bool any_pinned = false, other_owner = false;
            for (u32 i = 0; i < 16; ++i) {
                const u64 t = texel(bx, by, i);
                any_pinned = any_pinned || pinned[t] != 0;
                other_owner = other_owner || (owners[t] != bakes::kNoIndex && pinned[t] == 0);
            }
            if (!any_pinned) continue;
            const u64 block = u64{by} * kBlocksPerRow + bx;
            bakes::decode_stock_block(stock, set, block, decoded);
            for (u32 i = 0; i < 16; ++i)
                if (!other_owner || pinned[texel(bx, by, i)] != 0) bakes::put_stock_texel(decoded, i, out, set, texel(bx, by, i));
            if (!other_owner && bakes::stock_page_native(stock)) {
                out.from_stock[u64{set} * bakes::kSetBlocks + block] = 1;
                ++whole;
            }
        }
    }
    return whole;
}

}  // namespace

Result<FitRun> DxrBaker::fit_set(u32 set, u32 gi_samples, bool five, bakes::RawLighting& out, std::span<const gpu::Texel> texels,
                                 u32 smooth_radius, bool dilate, f32 filter_strength, bool stitch) {
    Impl& s = *impl_;
    const u32 slices = five ? 5 : 4;
    if (slices > out.slices_per_set) return fail<FitRun>(refusal("fit_set(): the RawLighting GI stride is narrower than this set's k."));
    if (s.gbuffer_set != set || !s.accum.resource) return fail<FitRun>(refusal("fit_set() needs this set's tile run."));
    if (gi_samples == 0) return fail<FitRun>(refusal("A fit needs at least one GI sample."));
    if ((smooth_radius != 0 || dilate || stitch) && texels.size() != kSetTexels)
        return fail<FitRun>(refusal("fit_set(): smoothing, seams and gutters need the set's whole G-buffer."));
    if (set >= out.set_count || out.gi.size() < gi_offset(set + 1, out.slices_per_set) || out.ao0.size() < (set + 1) * kSetTexels * 2
        || out.ao1.size() < (set + 1) * kSetTexels * 2 || out.dir_occ.size() < (set + 1) * kSetTexels
        || out.pun_occ.size() < (set + 1) * kSetTexels)
        return fail<FitRun>(refusal("fit_set(): the RawLighting buffers do not hold this set."));
    set_bake_pass("fit set " + std::to_string(set));
    if (Status ready = prepare_fit(s.device.get(), s.fit); !ready.ok()) return Result<FitRun>(diags(ready.diagnostics()));
    HRESULT hr = ensure_outputs(s.device.get(), s.fit, kSetTexels, slices);
    if (FAILED(hr)) return fail<FitRun>(failure("Allocating the fit outputs", hr));

    // The set's GI sums, read back and put through filter_gi before the fit reads them.
    double filter_cpu_ms = 0.0;
    const auto filter_accumulators = [&s, &filter_cpu_ms, filter_strength, set](std::span<const gpu::Texel> texels, u32 samples, bool filter) -> Result<GiFilterRun> {
        const u64 accum_bytes = kSetTexels * sizeof(gpu::Accum), direct_bytes = kSetTexels * sizeof(gpu::DirectAccum);
        ID3D12Device5* d = s.device.get();
        HRESULT hr = ensure_buffer(d, D3D12_HEAP_TYPE_READBACK, accum_bytes, D3D12_RESOURCE_FLAG_NONE,
                                   D3D12_RESOURCE_STATE_COPY_DEST, s.accum_readback);
        if (SUCCEEDED(hr))
            hr = ensure_buffer(d, D3D12_HEAP_TYPE_READBACK, direct_bytes, D3D12_RESOURCE_FLAG_NONE,
                               D3D12_RESOURCE_STATE_COPY_DEST, s.emitted_readback);
        if (SUCCEEDED(hr)) hr = s.compute.begin(0);
        if (FAILED(hr)) return fail<GiFilterRun>(failure("Reading the GI sums", hr));
        s.compute.list->CopyBufferRegion(s.accum_readback.resource.get(), 0, s.accum.resource.get(), 0, accum_bytes);
        s.compute.list->CopyBufferRegion(s.emitted_readback.resource.get(), 0, s.emitted.resource.get(), 0, direct_bytes);
        if (Status done = s.compute.finish(); !done.ok()) return Result<GiFilterRun>(diags(done.diagnostics()));
        std::vector<gpu::Accum> accum(kSetTexels);
        std::vector<gpu::DirectAccum> direct(kSetTexels);
        hr = read_back(s.accum_readback, accum.data(), accum_bytes);
        if (SUCCEEDED(hr)) hr = read_back(s.emitted_readback, direct.data(), direct_bytes);
        if (FAILED(hr)) return fail<GiFilterRun>(failure("Reading the GI sums", hr));

        const std::vector<f32> dump_before = gi_dump_luminance(accum);
        const auto filter_start = Clock::now();
        GiFilterRun run = gpusafe::cpu_step([&] { return filter_gi(texels, accum, direct, samples, kSetSize, filter, filter_strength); });
        filter_cpu_ms = ms_since(filter_start);
        if (!dump_before.empty()) dump_gi_filter(set, dump_before, accum, direct, run, samples);
        if (run.rims == 0 && !filter) return run;
        hr = ensure_buffer(d, D3D12_HEAP_TYPE_UPLOAD, accum_bytes, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ,
                           s.accum_upload);
        if (SUCCEEDED(hr)) hr = write_upload(s.accum_upload, accum.data(), accum_bytes);
        if (SUCCEEDED(hr)) hr = s.compute.begin(0);
        if (FAILED(hr)) return fail<GiFilterRun>(failure("Writing the filtered GI sums", hr));
        s.compute.list->CopyBufferRegion(s.accum.resource.get(), 0, s.accum_upload.resource.get(), 0, accum_bytes);
        if (Status done = s.compute.finish(); !done.ok()) return Result<GiFilterRun>(diags(done.diagnostics()));
        return run;
    };
    FitRun run;
    auto t0 = Clock::now();
    GiFilterRun filtered;
    if (texels.size() == kSetTexels && s.emitted.resource) {
        dump_chart_labels(set, texels);
        Result<GiFilterRun> pre = filter_accumulators(texels, gi_samples, smooth_radius != 0);
        if (!pre.ok()) return Result<FitRun>(diags(pre.diagnostics()));
        filtered = std::move(pre.value());
        out.report.texels_inside_geometry += filtered.inside;
    }
    run.filter_ms = ms_since(t0);

    t0 = Clock::now();
    const FitState& f = s.fit;
    FitConstants constants{static_cast<u32>(kSetTexels), five ? 1u : 0u, 1.f / static_cast<f32>(gi_samples), 0};
    const u64 gi_bytes = kSetTexels * slices * 8, vis_bytes = kSetTexels * 8;
    Status fitted = run_sliced(s.compute, kSetTexels, [&](ID3D12GraphicsCommandList4* list, u32 first, u64 texels, bool last) {
        constants.texel_first = first;
        list->SetPipelineState(f.pso.get());
        list->SetComputeRootSignature(f.rs.get());
        list->SetComputeRoot32BitConstants(kFitConstants, 4, &constants, 0);
        list->SetComputeRootShaderResourceView(kFitTables, f.tables.gpu());
        list->SetComputeRootShaderResourceView(kFitTexels, s.texels.gpu());
        list->SetComputeRootShaderResourceView(kFitAccum, s.accum.gpu());
        list->SetComputeRootUnorderedAccessView(kFitGi, f.gi.gpu());
        list->SetComputeRootUnorderedAccessView(kFitVis, f.vis.gpu());
        list->Dispatch(static_cast<UINT>((texels + 63) / 64), 1, 1);
        if (!last) return;
        buffer_barrier(list, f.gi, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
        buffer_barrier(list, f.vis, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
        list->CopyBufferRegion(f.readback.resource.get(), 0, f.gi.resource.get(), 0, gi_bytes);
        list->CopyBufferRegion(f.readback.resource.get(), gi_bytes, f.vis.resource.get(), 0, vis_bytes);
    });
    if (!fitted.ok()) return Result<FitRun>(diags(fitted.diagnostics()));
    run.fit_ms = ms_since(t0);

    const gpusafe::CpuStepScope cpu_only;   // the fit's fence has passed: the rest never touches the GPU
    t0 = Clock::now();
    void* mapped = nullptr;
    const D3D12_RANGE range{0, static_cast<SIZE_T>(gi_bytes + vis_bytes)};
    if (FAILED(hr = f.readback.resource->Map(0, &range, &mapped))) return fail<FitRun>(failure("Reading the fit", hr));
    std::memcpy(out.gi.data() + gi_offset(set, out.slices_per_set), mapped, gi_bytes);
    const u8* vis = static_cast<const u8*>(mapped) + gi_bytes;
    const u64 base = u64{set} * kSetTexels;
    parallel_spans(kSetTexels, [&](u64 begin, u64 end) {
        for (u64 t = begin; t < end; ++t) {
            const u8* v = vis + t * 8;
            std::memcpy(&out.ao0[(base + t) * 2], v, 2);
            std::memcpy(&out.ao1[(base + t) * 2], v + 2, 2);
            out.dir_occ[base + t] = v[4];
            out.pun_occ[base + t] = v[5];
        }
    });
    const D3D12_RANGE nothing{0, 0};
    f.readback.resource->Unmap(0, &nothing);
    if (filtered.rims != 0) {
        const u64 base_texel = u64{set} * kSetTexels;
        refill_u8(texels, filtered.invalid, kSetSize, std::span(out.ao0).subspan(base_texel * 2, kSetTexels * 2), 2);
        refill_u8(texels, filtered.invalid, kSetSize, std::span(out.ao1).subspan(base_texel * 2, kSetTexels * 2), 2);
        refill_u8(texels, filtered.invalid, kSetSize, std::span(out.dir_occ).subspan(base_texel, kSetTexels), 1);
        refill_u8(texels, filtered.invalid, kSetSize, std::span(out.pun_occ).subspan(base_texel, kSetTexels), 1);
    }
    double lap[5]{};
    auto lap_start = Clock::now();
    const auto next_lap = [&lap_start](double& into) { into = ms_since(lap_start); lap_start = Clock::now(); };
    next_lap(lap[0]);
    if (smooth_radius != 0)
        smooth_gi(filtered.sided.empty() ? texels : std::span<const gpu::Texel>(filtered.sided), set, slices, smooth_radius, filtered.emitter_lum, filtered.emitter_variance, filter_strength, out);
    if (smooth_radius != 0) {
        const u64 first = u64{set} * kSetTexels;
        smooth_shadow_edges(texels, kSetSize, std::span(out.dir_occ).subspan(first, kSetTexels));
        smooth_shadow_edges(texels, kSetSize, std::span(out.pun_occ).subspan(first, kSetTexels));
    }
    next_lap(lap[1]);
    if (stitch) stitch_fitted(texels, set, slices, out);
    next_lap(lap[2]);
    if (dilate) dilate_gutters(texels, set, slices, out);
    next_lap(lap[3]);
    fill_point_texels(s.point_fills, set, slices, out);
    next_lap(lap[4]);
    run.readback_ms = ms_since(t0);
    bake_log("fit set %u: filter %.0f ms (filter_gi %.0f ms), fit %.0f ms, copy %.0f ms, smooth %.0f ms, stitch %.0f ms, dilate %.0f ms, "
             "points %.0f ms", set, run.filter_ms, filter_cpu_ms, run.fit_ms, lap[0], lap[1], lap[2], lap[3], lap[4]);
    if (texel_light_log_on()) run.buried = std::move(filtered.invalid);
    return run;
}

Result<std::vector<u16>> DxrBaker::fit_samples(std::span<const bakes::IrradianceSamples> samples,
                                               std::span<const Vec3> normals, bool five, bool sphere) {
    using R = std::vector<u16>;
    Impl& s = *impl_;
    if (samples.empty() || (!five && normals.size() != samples.size()))
        return fail<R>(refusal("fit_samples() needs samples, and a normal per texel for 4-slice."));
    if (sphere && five) return fail<R>(refusal("The sphere set fits 4-slice lobes only."));
    set_bake_pass("fit samples");
    if (Status ready = prepare_fit(s.device.get(), s.fit); !ready.ok()) return Result<R>(diags(ready.diagnostics()));
    const u32 slices = five ? 5 : 4;
    const u64 count = samples.size();
    std::vector<f32> input(count * kSamplesStride, 0.f);
    for (u64 t = 0; t < count; ++t) {
        f32* row = &input[t * kSamplesStride];
        std::memcpy(row, &samples[t].e[0][0], sizeof samples[t].e);
        if (!five) std::memcpy(row + bakes::kFitNormals * 3, &normals[t], sizeof(Vec3));
    }
    FitState& f = s.fit;
    HRESULT hr = ensure_outputs(s.device.get(), f, count, slices);
    if (SUCCEEDED(hr))
        hr = ensure_buffer(s.device.get(), D3D12_HEAP_TYPE_UPLOAD, input.size() * sizeof(f32), D3D12_RESOURCE_FLAG_NONE,
                           D3D12_RESOURCE_STATE_GENERIC_READ, f.input);
    if (SUCCEEDED(hr)) hr = write_upload(f.input, input.data(), input.size() * sizeof(f32));
    if (FAILED(hr)) return fail<R>(failure("Preparing the sample fit", hr));
    FitConstants constants{static_cast<u32>(count), five ? 1u : 0u, 1.f, 0};
    const u64 gi_bytes = count * slices * 8;
    Status fitted = run_sliced(s.compute, count, [&](ID3D12GraphicsCommandList4* list, u32 first, u64 texels, bool last) {
        constants.texel_first = first;
        list->SetPipelineState(f.samples_pso.get());
        list->SetComputeRootSignature(f.samples_rs.get());
        list->SetComputeRoot32BitConstants(kFsConstants, 4, &constants, 0);
        list->SetComputeRootShaderResourceView(kFsTables, sphere ? f.sphere_tables.gpu() : f.tables.gpu());
        list->SetComputeRootShaderResourceView(kFsSamples, f.input.gpu());
        list->SetComputeRootUnorderedAccessView(kFsGi, f.gi.gpu());
        list->Dispatch(static_cast<UINT>((texels + 63) / 64), 1, 1);
        if (!last) return;
        buffer_barrier(list, f.gi, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
        list->CopyBufferRegion(f.readback.resource.get(), 0, f.gi.resource.get(), 0, gi_bytes);
    });
    if (!fitted.ok()) return Result<R>(diags(fitted.diagnostics()));
    R out(count * slices * 4);
    if (FAILED(hr = read_back(f.readback, out.data(), gi_bytes))) return fail<R>(failure("Reading the sample fit", hr));
    return out;
}

Result<bakes::RawLighting> bake_lightmaps(DxrBaker& dxr, const bakes::BakeInputs& in, const bakes::ChartPlan& plan,
                                          const bakes::LightTree& tree, BakeProgress& progress,
                                          const std::atomic<bool>& cancel, LightmapBakeTimes* times, u32 gi_seed,
                                          const bakes::LightmapRebake* rebake) {
    using R = Result<bakes::RawLighting>;
    const auto t_start = Clock::now();
    LightmapBakeTimes local;
    LightmapBakeTimes& tm = times != nullptr ? *times : local;
    tm = {};
    auto t0 = Clock::now();
    set_bake_pass("scene upload");
    Result<SceneStats> scene = dxr.prepare_scene(in, shell_instances(in));
    if (!scene.ok()) return R(diags(scene.diagnostics()));
    const double scene_ms = ms_since(t0);
    set_bake_pass("lights and GI setup");
    if (Status lit = dxr.set_lights(tree.lights); !lit.ok()) return R(diags(lit.diagnostics()));
    if (Status gi = dxr.prepare_gi(in, tree); !gi.ok()) return R(diags(gi.diagnostics()));
    Result<VisibilityConstants> visibility = gpusafe::cpu_step([&] { return visibility_constants(in, tree.lights); });
    if (!visibility.ok()) return R(diags(visibility.diagnostics()));
    const double setup_ms = ms_since(t0) - scene_ms;
    Result<RayRates> rates = dxr.measure(1u << 21);   // sizes k for this scene
    if (!rates.ok()) return R(diags(rates.diagnostics()));
    tm.prepare_ms = ms_since(t0);
    bake_log("prepare: scene and acceleration structures %.0f ms, lights and GI setup %.0f ms, measure %.0f ms", scene_ms, setup_ms,
             tm.prepare_ms - scene_ms - setup_ms);

    const u8 level_k = bakes::gi_slices_of(bakes::level_gi_encoding(in));
    std::vector<u8> set_slices(plan.set_count, level_k);
    std::copy_n(plan.set_slices.begin(), std::min<std::size_t>(plan.set_slices.size(), plan.set_count), set_slices.begin());
    u32 slices = level_k;
    for (const u8 k : set_slices) slices = std::max<u32>(slices, k);
    const u32 samples = std::max(in.preset.texel_samples, 1u);
    bakes::RawLighting out;
    out.key = in.keys.lighting;
    out.set_count = plan.set_count;
    out.slices_per_set = slices;
    out.set_slices = set_slices;
    out.gi.resize(u64{plan.set_count} * slices * kSetTexels * 4);
    out.ao0.resize(u64{plan.set_count} * kSetTexels * 2);
    out.ao1.resize(u64{plan.set_count} * kSetTexels * 2);
    out.dir_occ.resize(u64{plan.set_count} * kSetTexels);
    out.pun_occ.resize(u64{plan.set_count} * kSetTexels);
    out.owners.assign(u64{plan.set_count} * kSetTexels, bakes::kNoIndex);
    const bakes::LightmapBase* base = rebake != nullptr ? rebake->base : nullptr;
    if (base != nullptr) out.from_base.assign(plan.set_count, 0);
    const auto in_base = [&](u32 set) {
        return base != nullptr && set < base->raw.set_count && base->raw.set_slices[set] == set_slices[set];
    };
    const auto base_owner = [&](u32 set, u64 t) { return base->raw.owners[u64{set} * kSetTexels + t]; };
    // "Keep original bake": a stock static still on its stock chart keeps the stock lit page's texels, in every mode.
    std::vector<u8> keeps_stock(in.instances.size(), 0);
    u32 recharted_pins = 0;
    for (std::size_t i = 0; i < in.instances.size() && i < plan.instances.size(); ++i) {
        const bakes::BakeInstance& inst = in.instances[i];
        if ((inst.flags & bakes::kKeepStock) == 0 || (inst.flags & bakes::kReceiver) == 0 || bakes::pins_ignored_by_mutant()) continue;
        const bakes::InstanceChart& chart = plan.instances[i];
        const bool on_stock_chart = inst.stock_set >= 0 && chart.set == inst.stock_set && !chart.new_chart
                                    && static_cast<u32>(chart.set) < plan.set_count
                                    && bakes::stock_page_holds(in.stock.page, static_cast<u32>(chart.set), set_slices[static_cast<u32>(chart.set)]);
        if (on_stock_chart) keeps_stock[i] = 1;
        else ++recharted_pins;
    }
    if (in.stock_base || std::ranges::any_of(keeps_stock, [](u8 k) { return k != 0; }))
        out.from_stock.assign(u64{plan.set_count} * bakes::kSetBlocks, 0);
    const auto stock_holds = [&](u32 set) { return bakes::stock_page_holds(in.stock.page, set, set_slices[set]); };
    u64 stock_texels = 0, stock_blocks = 0;

    std::vector<bakes::PunOccOverlap> punocc_overlaps;
    std::vector<bool> charted(plan.set_count, false);
    for (const bakes::InstanceChart& c : plan.instances)
        if (c.set >= 0 && static_cast<u32>(c.set) < plan.set_count) charted[static_cast<u32>(c.set)] = true;
    // A set counts in the progress by the chart blocks it holds; the volumes that follow take about 5 % of the time.
    std::vector<double> blocks_before(plan.set_count + 1, 0.0);
    for (const bakes::InstanceChart& c : plan.instances) {
        if (c.set < 0 || static_cast<u32>(c.set) >= plan.set_count) continue;
        for (u32 k = 0; k < c.span_count; ++k) blocks_before[static_cast<u32>(c.set) + 1] += plan.spans[c.first_span + k].count;
    }
    for (u32 set = 0; set < plan.set_count; ++set) blocks_before[set + 1] += blocks_before[set];
    const double surfaces = in.bake_volumes && !in.volumes.empty() ? 0.95 : 1.0;
    const auto done_at = [&](u32 set, double part) {
        return surfaces * std::lerp(blocks_before[set], blocks_before[set + 1], part) / std::max(blocks_before.back(), 1.0);
    };
    for (u32 set = 0; set < plan.set_count; ++set) {
        if (cancel.load(std::memory_order_relaxed)) return R(std::vector<Diagnostic>{bake_cancelled()});
        const bool five = set_slices[set] == 5;
        if (!charted[set]) {
            const gpusafe::CpuStepScope cpu_only;
            fill_uncharted(out, set, five);
            if (in.stock_base && stock_holds(set)) {
                stock_blocks += put_stock_texels(in.stock.page, set, out.owners.data() + u64{set} * kSetTexels,
                                                 std::vector<u8>(kSetTexels, 1), out);
                continue;
            }
            if (in_base(set)) {
                bool empty = true;
                for (u64 t = 0; t < kSetTexels && empty; ++t) empty = base_owner(set, t) == bakes::kNoIndex;
                if (empty) {
                    copy_base_set(base->raw, out, set);
                    out.from_base[set] = 1;
                }
            }
            continue;
        }
        t0 = Clock::now();
        Result<std::vector<gpu::Texel>> gbuffer = dxr.build_gbuffer(in, plan, set, true);
        if (!gbuffer.ok()) return R(diags(gbuffer.diagnostics()));
        tm.gbuffer_ms += ms_since(t0);
        std::optional<gpusafe::CpuStepScope> cpu_only(std::in_place);
        u32* owners = out.owners.data() + u64{set} * kSetTexels;
        const std::span<const TlasRow> rows = dxr.tlas_rows();
        for (u64 t = 0; t < kSetTexels; ++t) {
            const u32 row = gbuffer.value()[t].instance;
            if (row != bakes::kNoIndex && row < rows.size()) owners[t] = rows[row].instance;
        }
        std::vector<u8> pinned;
        const bool over_stock = in.stock_base && stock_holds(set);
        if (!out.from_stock.empty()) {
            pinned.assign(kSetTexels, 0);
            u64 count = 0;
            // Over the game's own bake a traced chart's gutters live only in the 4x4 blocks it owns texels of: every
            // other block keeps the stock bytes whole, so the game's original bake around a new chart is untouched.
            const auto block_of = [](u64 t) { return t / kSetSize / 4 * (kSetSize / 4) + t % kSetSize / 4; };
            std::vector<u8> traced_block;
            if (over_stock) {
                traced_block.assign(bakes::kSetBlocks, 0);
                for (u64 t = 0; t < kSetTexels; ++t)
                    if (owners[t] != bakes::kNoIndex && keeps_stock[owners[t]] == 0) traced_block[block_of(t)] = 1;
            }
            for (u64 t = 0; t < kSetTexels; ++t) {
                const bool kept = owners[t] != bakes::kNoIndex ? keeps_stock[owners[t]] != 0 : over_stock && traced_block[block_of(t)] == 0;
                if (!kept) continue;
                pinned[t] = 1;
                ++count;
            }
            stock_texels += count;
            if (count == 0) pinned.clear();
        }
        const auto is_pinned = [&](u64 t) { return !pinned.empty() && pinned[t] != 0; };
        const auto put_stock = [&](std::span<const u8> mask) { stock_blocks += put_stock_texels(in.stock.page, set, owners, mask, out); };
        std::vector<u8> keep;
        std::vector<u8> traced;
        if (in_base(set)) {
            keep.assign(kSetTexels, 0);
            traced.assign(kSetTexels, 0);
            bool same_layout = true;
            u64 trace_count = 0;
            for (u64 t = 0; t < kSetTexels; ++t) {
                const u32 owner = owners[t];
                const u32 was = base_owner(set, t);
                const bool same = owner == bakes::kNoIndex
                                      ? was == bakes::kNoIndex
                                      : was != bakes::kNoIndex && base->nodeids[was] == in.instances[owner].nodeid;
                same_layout = same_layout && same;
                if (owner == bakes::kNoIndex || is_pinned(t)) continue;
                if (same && rebake->retrace[owner] == 0) {
                    keep[t] = 1;
                } else {
                    traced[t] = 1;
                    ++trace_count;
                }
            }
            tm.retraced_texels += trace_count;
            if (trace_count == 0 && same_layout) {
                copy_base_set(base->raw, out, set);
                if (pinned.empty()) out.from_base[set] = 1;
                else put_stock(pinned);
                continue;
            }
        } else if (!pinned.empty()) {
            bool traced_any = false;
            for (u64 t = 0; t < kSetTexels && !traced_any; ++t) traced_any = owners[t] != bakes::kNoIndex && pinned[t] == 0;
            if (!traced_any) {
                put_stock(std::vector<u8>(kSetTexels, 1));
                continue;
            }
        }
        if (!keep.empty() || !pinned.empty()) {
            for (u64 t = 0; t < kSetTexels; ++t)
                if ((!keep.empty() && keep[t] != 0) || is_pinned(t)) gbuffer.value()[t].instance = bakes::kNoIndex;
            cpu_only.reset();
            if (Status masked = dxr.set_texels(set, gbuffer.value()); !masked.ok()) return R(diags(masked.diagnostics()));
            cpu_only.emplace();
        }
        bakes::count_punocc_overlaps(in.lights, gbuffer.value(), punocc_overlaps);
        cpu_only.reset();
        t0 = Clock::now();
        set_bake_share({done_at(set, 0.0), done_at(set, 0.02)});
        Result<TileRun> vis = dxr.run_visibility_tiles(set, samples, visibility.value(), progress, cancel);
        if (!vis.ok()) return R(diags(vis.diagnostics()));
        tm.visibility_ms += ms_since(t0);
        if (vis.value().cancelled) return R(std::vector<Diagnostic>{bake_cancelled()});
        t0 = Clock::now();
        set_bake_share({done_at(set, 0.02), done_at(set, 0.95)});
        Result<TileRun> gi = dxr.run_gi_tiles(set, samples, gi_seed, progress, cancel);
        set_bake_share({surfaces, 1.0});   // the volumes', unless another set follows
        if (!gi.ok()) return R(diags(gi.diagnostics()));
        tm.gi_ms += ms_since(t0);
        for (const TileRun* run : {&vis.value(), &gi.value()}) {
            tm.tiles += run->tiles_done;
            for (double ms : run->tile_gpu_ms) tm.max_tile_ms = std::max(tm.max_tile_ms, ms);
        }
        if (gi.value().cancelled) return R(std::vector<Diagnostic>{bake_cancelled()});
        Result<FitRun> fitted = dxr.fit_set(set, samples, five, out, gbuffer.value(), in.preset.gi_smooth_radius,
                                            in.preset.dilate_gutters, in.preset.gi_filter_strength, in.preset.stitch_seams);
        if (!fitted.ok()) return R(diags(fitted.diagnostics()));
        cpu_only.emplace();
        if (!keep.empty()) {
            const std::vector<u8> reached = grow(std::move(traced), 2);
            for (u64 t = 0; t < kSetTexels; ++t)
                if (keep[t] != 0 || (owners[t] == bakes::kNoIndex && reached[t] == 0)) copy_base_texel(base->raw, out, set, t);
        }
        if (!pinned.empty()) put_stock(pinned);
        if (texel_light_log_on()) log_new_instance_texel_lights(in, dxr.tlas_rows(), gbuffer.value(), fitted.value().buried, out, set);
        tm.fit_ms += fitted.value().fit_ms;
        tm.filter_ms += fitted.value().filter_ms;
        tm.readback_ms += fitted.value().readback_ms;
        ++tm.sets;
    }
    tm.total_ms = ms_since(t_start);
    if (!out.from_stock.empty())
        bake_log("keep original bake: %llu texels from the stock page, %llu blocks byte-exact", static_cast<unsigned long long>(stock_texels),
                 static_cast<unsigned long long>(stock_blocks));
    if (recharted_pins > 0) {
        out.report.warnings.push_back({Severity::Warning, "BAKE.PIN.RECHARTED",
                                       std::to_string(recharted_pins) + " static(s) set to keep the original bake were scaled or "
                                       "charted again, so they have no original texels and were baked again.", {}, {}});
    }
    out.report.stages = {{"prepare", tm.prepare_ms}, {"gbuffer", tm.gbuffer_ms}, {"visibility", tm.visibility_ms},
                         {"gi", tm.gi_ms},           {"filter", tm.filter_ms},    {"fit", tm.fit_ms},          {"readback", tm.readback_ms}};
    out.report.sample_batch = dxr.sample_batch();
    out.report.adapter = dxr.adapter();
    // The bake log only: on stock arena the stock lights 19 and 80 overlap too, and nothing marks a light as the
    // owner's yet, so an Issues row would warn on every bake of an unedited level.
    for (Diagnostic& d : bakes::punocc_overlap_warnings(in.lights, punocc_overlaps)) {
        bake_log("%s: %s", d.code.c_str(), d.message.c_str());
        out.report.warnings.push_back(std::move(d));
    }
    return out;
}

}  // namespace echo::render::bake
