#pragma once

// Lightmap chart planning (BAKE design 4.2, packet BK4a). `plan_charts(const BakeInputs&)` in bake.hpp
// is the frozen entry point; this header adds what gather, the validator and C-CHART need beside it.
//
// Every raster here is conservative: a texel belongs to a chart when any of the chart's triangles
// touches the texel's square. The measurement, the packer and the validator share that one rule, so
// a padding measured on the stock atlas means the same thing when the packer enforces it.

#include <span>
#include <vector>

#include <echo_contracts.hpp>
#include <echo/bakes/bake_types.hpp>

namespace echo::bakes {

inline constexpr u32 kAtlasSize = 1024;       // every stock lightmap slice is 1024^2 (3.1)
inline constexpr u32 kMaxLightmapSets = 255;  // the design's lightmap set limit; past it plan_charts refuses with BAKE.ATLAS_FULL

// Test levers for C-CHART's must-fail arms. Production uses the defaults through plan_charts(inputs).
struct ChartPlanOptions {
    bool per_axis_scale_rule{true};   // false: judge a rescale by the uniform (volume) ratio instead
    bool respect_occupancy{true};     // false: pack as though every existing set were empty
    bool reserve_each_island{true};   // false: reserve a prop's islands only after all are placed, so they stack
    u32 max_sets{kMaxLightmapSets};   // lower it to reach BAKE.ATLAS_FULL without 255 full sets
    // false: refuse what the plan otherwise works around (no density, unusable lightmap UVs, a full lightmap, a prop
    // whose islands fit no set) instead of using the typical density, projecting, shrinking or leaving the prop out.
    bool heal{true};
};
Result<ChartPlan> plan_charts(const BakeInputs&, const ChartPlanOptions&);

// Lightmap UVs for a mesh that has none (or none the plan can use), in metres at `world`'s scale: every smooth
// piece of its surface is unfolded flat, exact on flat and singly curved pieces, and lies apart from the others.
std::vector<Vec2> unfolded_lightmap_uvs(const BakeMesh&, const Affine3x4& world);

// The detail of an added object's chart, on its own or unfolded UVs. The level's own density is the least; above it,
// small and middle-sized objects get what the game gives its own (16 to 23 texels/m up to 16 m, 8 at 16 to 64 m in
// mpl_arena_a), and a large one so much that its largest chart takes kFittedSideTexels squared. On a map with many
// objects all of them get evenly less, so that the lightmaps and the bake stay about the size the plain density gives.
inline constexpr f32 kFittedTexelsPerMetre = 18.f;
inline constexpr f32 kFittedSideTexels = 256.f;

// A static the game will draw without its baked lighting (BAKEPARITY.md). The engine binds no irradiance volume to a
// static that has a lightmap page, so a receiver whose stock pixel shader samples no GI array gets indirect light 0;
// so does one with a mesh the bake has no lightmap UVs for, or one the plan packed into no set. `material` names the
// material for ShaderReadsNoGi.
enum class UnbakedWhy : u8 { ShaderReadsNoGi, NoLightmapUv, NotCharted };
struct UnbakedObject { ActorId actor{}; u64 nodeid{}; UnbakedWhy why{}; u64 material{}; };
// One entry per affected receiver, its first reason in enum order. `plan` may be null: NotCharted is then not judged.
// ShaderReadsNoGi is judged on added or moved statics only (kNewInstance): a stock one is drawn so by the stock game.
std::vector<UnbakedObject> unbaked_in_game(const BakeInputs&, const ChartPlan* plan);
// The "because ..." clause of "<object> won't show baked lighting in game because ...".
std::string unbaked_reason(const UnbakedObject&);
// Whether a message carrying unbaked_reason's clause gives the ShaderReadsNoGi reason.
bool unbaked_for_shader(std::string_view message);
// The bake report's rows for them: Warning kUnbakedInGameCode, message unbaked_reason, subject the nodeid as 0x%016llX.
inline constexpr const char* kUnbakedInGameCode = "BAKE.UNBAKED_IN_GAME";
std::vector<Diagnostic> unbaked_in_game_warnings(const BakeInputs&, const ChartPlan&);

// 4.2 step 5: a kept chart whose instance was rescaled past 2x on an axis (per_axis) or in volume
// (the uniform must-fail rule) is re-allocated.
bool chart_needs_realloc(const BakeInstance&, bool per_axis);

// What the stock baker did on this level, measured from the level's own stock charts (open item O7)
// at each chart's own scale, so edits to kept props do not move it. Gather fills
// StockLayout::texels_per_metre and pad_texels from it; the result depends on stock data only.
struct StockChartMetrics {
    u32 rows_measured{};
    f32 texels_per_metre{};             // world-area-weighted median over stock rows
    f32 texels_per_metre_p10{}, texels_per_metre_p90{};
    u32 pad_texels{};                   // the most common per-chart gap to another instance's chart
    std::vector<u32> gap_histogram;     // per chart: its gap to the nearest other instance; [0..kGapSearch], last = none within reach
    u32 charts_overlapping{};           // charts whose texels another instance's chart also touches
};
inline constexpr u32 kGapSearch = 8;

// The typical stock level's lightmap detail, for new charts on a level that neither has nor was made from
// a baked level (a menu level, say). It is the median, over the 21 distinct baked stock levels, of each
// level's own measure above; the middle 15 levels lie between 14.6 and 28 texels/m. Every baked level
// measures a 1-texel pad.
inline constexpr f32 kTypicalStockTexelsPerMetre = 18.f;
inline constexpr u32 kTypicalStockPadTexels = 1;
StockChartMetrics measure_stock_charts(const BakeInputs&);

// The validator (C-CHART). New charts are the ones the plan made; kept stock charts are stock data
// and are reported, never judged. A new chart is judged island by island, the islands taken from its
// source UVs, so two islands of one prop may not share texels or sit inside each other's padding.
struct ChartPlanCheck {
    u32 instances_mismatched{};     // plan.instances not parallel to inputs.instances
    u32 rows_unsorted_or_duplicate{};
    u32 spans_without_row{};        // an instance span absent from meshes_rows, or differing from it
    u32 spans_out_of_pool{};
    u32 rows_count_mismatch{};      // new rows whose count != mesh vertex_count
    u32 new_rows_without_source{};  // new rows whose source UVs (the islands' partition) cannot be found
    u32 stock_rows_count_mismatch{};
    u32 sets_out_of_range{};        // new charts outside [0, set_count); stock rows under word8 -1 are stock
    u32 new_texels_overlapping{};   // texels a new island shares with another chart or another island, its own prop's included
    u32 new_texels_inside_pad{};    // new-island texels closer than pad_texels to another chart or island
    u32 stock_texels_overlapping{}; // stock charts sharing texels with each other (reported only)
    bool ok() const noexcept {
        return instances_mismatched == 0 && rows_unsorted_or_duplicate == 0 && spans_without_row == 0
            && spans_out_of_pool == 0 && rows_count_mismatch == 0 && new_rows_without_source == 0 && sets_out_of_range == 0
            && new_texels_overlapping == 0 && new_texels_inside_pad == 0;
    }
};
ChartPlanCheck check_chart_plan(const BakeInputs&, const ChartPlan&);

// Chart-local islands of one mesh's lightmap UVs: triangles joined by a shared vertex or by vertices
// with bit-identical UVs. island_of_triangle[t] indexes the islands, numbered by first triangle.
struct UvIslands {
    std::vector<u32> island_of_triangle;
    u32 count{};
};
UvIslands uv_islands(std::span<const u32> indices, std::span<const Vec2> uv);

inline Vec2 unpack_lightuv(u32 packed) noexcept {
    return {static_cast<f32>(packed & 0xFFFFu) / 65535.f, static_cast<f32>(packed >> 16) / 65535.f};
}

}  // namespace echo::bakes
