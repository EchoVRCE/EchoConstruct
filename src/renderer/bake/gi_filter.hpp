#pragma once
// The Final bake's GI filter, on the accumulated SH before the lobe fit (DIAG_BAKE_BLOTCH.md §6):
// buried texels refilled from their chart, the bounce share filtered by the G-buffer alone, the emitter
// share against each texel's own sample noise so emitter shapes stay sharp. After the fit, stitch_seams makes
// the two sides of every UV seam agree. Guided by G-buffer data and per-texel statistics only: nothing per map.
#include <echo/bakes/bake_gpu_layout.hpp>
#include <echo/bakes/bake_types.hpp>

#include <algorithm>
#include <span>
#include <thread>
#include <vector>

namespace echo::render::bake {

// [0, count) cut into one contiguous span per worker, over half the cores (the user keeps using the PC
// while a bake runs). Callers keep each index's work independent of the others, so the bytes never
// depend on the split.
template <typename SpanFn>
void parallel_spans(u64 count, SpanFn&& span_fn) {
    const u64 workers = std::max(1u, std::thread::hardware_concurrency() / 2);
    const u64 per = (count + workers - 1) / workers;
    std::vector<std::thread> pool;
    pool.reserve(workers);
    for (u64 begin = 0; begin < count; begin += per)
        pool.emplace_back([&span_fn, begin, end = std::min(count, begin + per)] { span_fn(begin, end); });
    for (std::thread& t : pool) t.join();
}

// A texel whose first GI rays met back faces this often is inside geometry: its own value is not light.
inline constexpr float kInsideShare = 0.5f;

// Whether no chart triangle holds the texel's centre (bake_gbuffer.hlsl marks it in tan.w): the texel only touches its chart, often
// past a crease. The original bakes texel centres and gives such a texel the mean of its baked neighbours in every page.
inline bool centre_outside(const bakes::gpu::Texel& t) { return t.tan[3] > 1.5f || t.tan[3] < -1.5f; }
// Edge stops in sigmas of the two texels' emitter-share sample noise: a luminance step this large keeps ~1/e
// of a tap. The emitter filter compares raw sums; Final's post-fit smoothing compares the already filtered
// share, whose steps are real at fewer sigmas, so it stops tighter. One setting for every map (BAKEFINAL).
inline constexpr float kEmitterNoiseStops = 3.f;
inline constexpr float kSmoothNoiseStops = 1.5f;

struct GiFilterRun {
    std::vector<u8> invalid;     // per texel: inside geometry, so its own GI is not light
    u32 inside{};                // texels found inside geometry
    u32 rims{};                  // texels whose centre lies outside their chart: these are refilled
    std::vector<bakes::gpu::Texel> sided;   // the texels with buried ones on a row of their own, so no filter mixes the two sides
    u32 refilled{};              // of those, refilled from in-chart neighbours
    // Filled only when filtering, per texel: the filtered emitter share's DC luminance and its variance as
    // the filter carried it, in the units of the GI sums. The post-fit smoothing stops on them.
    std::vector<float> emitter_lum;
    std::vector<float> emitter_variance;
};

// The set's buried texels (back-face share over kInsideShare), refilled in `accum` from in-chart
// neighbours; with `filter`, accum.sh becomes the filtered emitter share plus the filtered bounce share.
// `texels` and `accum` span the set; `direct` is the GI pass's emitter share of accum.sh.
GiFilterRun filter_gi(std::span<const bakes::gpu::Texel> texels, std::span<bakes::gpu::Accum> accum,
                      std::span<const bakes::gpu::DirectAccum> direct, u32 samples, u32 size, bool filter,
                      f32 stops_scale = 1.f);   // multiplies kEmitterNoiseStops: BakePreset::gi_filter_strength

// For scoring, only when ECHO_BAKE_CHART_DUMP names a folder: <folder>/charts_<set>.bin holds every texel's TLAS
// row as u32 (kNoIndex out of chart), then its normal as three snorm8, so a metric can tell a chart's inside
// from a window that crosses charts or creases. <folder>/texels_<set>.bin holds each texel's world position and
// world size as four f32, so a metric can find the texels that meet across a seam in the world.
void dump_chart_labels(u32 set, std::span<const bakes::gpu::Texel> texels);

// The DC luminance of each texel's GI sum, only when ECHO_BAKE_CHART_DUMP names a folder (empty otherwise).
std::vector<float> gi_dump_luminance(std::span<const bakes::gpu::Accum> accum);
// With `before` from gi_dump_luminance: <folder>/gi_<set>.bin holds per texel five f32: its first rays'
// back-face share, the DC luminance before and after filter_gi, 1 where filter_gi called it inside, and the
// DC luminance of the GI pass's emitter share (the rest of the sum is bounce).
void dump_gi_filter(u32 set, std::span<const float> before, std::span<const bakes::gpu::Accum> after,
                    std::span<const bakes::gpu::DirectAccum> direct, const GiFilterRun& run, u32 samples);

struct SeamStitchRun {
    u32 edge_texels{};   // surface texels on their chart's edge
    u32 stitched{};      // of those, met by another chart's edge in the world and set to the seam's value
};

// Every chart-edge texel that another chart's edge meets in the world (within kStitchReach texel sizes, facing
// the same way, on its plane) takes the distance-weighted mean of both sides' edge texels there, and the two
// rings inside it ease toward it, so a UV seam on one surface shows no step. `values` holds `planes` planes of
// size * size texels, 4 floats each, linear in light (the fitted slices).
SeamStitchRun stitch_seams(std::span<const bakes::gpu::Texel> texels, u32 size, std::span<f32> values, u32 planes);

// Each texel `invalid` marks takes the mean of its valid in-chart neighbours, ring by ring, in an
// interleaved u8 plane of `stride` channels.
void refill_u8(std::span<const bakes::gpu::Texel> texels, std::span<const u8> invalid, u32 size, std::span<u8> plane,
               u32 stride);

// A baked shadow page (DirOcc, PunOcc) through a 3x3 [1 2 1] filter inside each chart row, in place. Stock's
// pages carry exactly this ramp; without it an edge flips in one texel, which a bilinear read shows as steps.
// It does not stop at creases, as stock's does not.
void smooth_shadow_edges(std::span<const bakes::gpu::Texel> texels, u32 size, std::span<u8> plane);

}  // namespace echo::render::bake
