#pragma once
// The texture, probe and budget-cap steps of a Quest export (QUEST_EXPORT_DESIGN §12.3). P3 implements.
#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <echo/quest/budget.hpp>
#include <echo/quest/emit_quest.hpp>
#include <echo/quest/texture_quest_encode.hpp>

namespace echo::quest {

inline constexpr u64 kQuestEncodeCacheBytes = 8ull << 30;
// A PC stock texture level the export needs and cannot read stops it, whether the emitter or the texture step reads it.
struct StockLevelUnreadable {
    std::string_view code, message;
};
inline constexpr StockLevelUnreadable kStockLevelUnreadable{
    "QUEST.EMIT.REPORT.DEFECT", "a PC stock texture level the level needs cannot be read; check the PC game files"};
inline constexpr u32 kLobeSlices = 4;   // PC light maps: the average light and its direction, for each set of surfaces
// Which way the surface at each texel of such a light map faces, in world axes times 127, its sets one after another.
// All zero in a set no surface uses.
struct LightMapFacing {
    u32 width{}, height{};
    std::vector<std::array<std::int8_t, 3>> faces;
};
struct TextureStepInputs {
    QuestEncodeOptions          encode;            // overrides from plan.textures; cache = v2 cache
    std::optional<u32>          texture_max_dim;   // plan.budget cap
    unsigned                    workers = 0;
    QuestEmitProgress*          progress = nullptr;
    EmitMode                    mode = EmitMode::Full;
    std::span<const u64>        probe_sets;        // probe resource names: an override naming one is not reported dropped
    // Reads a streamed level whose row is empty (a PC stock level, read only while its texture converts and freed
    // after); null leaves such a row empty.
    std::function<Result<std::vector<u8>>(u64 asset)> read_streamed_level;
    // Takes each encoded row out of memory as soon as its texture is done (called from the workers); the row keeps
    // its key with empty bytes. Null keeps every row in memory.
    std::function<Status(EmitRow&)> park;
    const std::unordered_map<u64, u32>* lightmap_sets = nullptr;   // light maps by name: the surfaces' worth of slices each holds
    const std::unordered_map<u64, LightMapFacing>* light_map_facing = nullptr;   // by light map, for the four-slice ones
    const std::unordered_set<u64>*      unused = nullptr;          // textures left out: they leave the streaming lists
};
// The size a PC texture is planned at before it is encoded, its light map slices already merged.
std::optional<BudgetTexture> planned_texture(std::span<const u8> pc_header, std::optional<u32> lightmap_sets);
// What stock Quest compresses a PC format to; raw when it keeps the format uncompressed or never ships it.
Footprint stock_footprint(u32 pc_dxgi);
// F7 over every texture group; fills each group's rows with the Quest container (Full) and one BudgetTexture each.
Status run_texture_steps(std::span<EmitGroup> textures, const EmitContext&, ConversionReport&, const TextureStepInputs&,
                         std::vector<BudgetTexture>& budget_out);
// F8 probe set with probes, the inverse of pc_probe_set: ASTC 8x8 cubes, as every stock Quest level has them, holding
// radiance as colour x alpha x kQuestProbeRange. `forced` (a texture override naming the set) forces the footprint;
// raw is BGRA8 with the same split.
inline constexpr Footprint kQuestProbeFootprint{8, 8};
struct ProbeTranscode {
    std::vector<u8> resource, sidecar;
    double          clipped_fraction{};   // texels brighter than kQuestProbeRange
    Footprint       footprint;
    u32             quest_format{};       // the cube format word written
    bool            overridden{};
};
Result<ProbeTranscode> quest_probe_set(std::span<const u8> pc_resource, std::span<const u8> pc_sidecar, const QuestEncodeOptions& = {},
                                       const QuestTextureOverride* forced = nullptr);

struct ProbeStepInputs {
    QuestEncodeOptions encode;   // cache and cancel; overrides by texture name as the plan holds them
    EmitMode           mode = EmitMode::Full;
};
// One probe set's rows: transcodes them (Full) and adds the set's QS.F8.PROBE_TRANSCODED, PROBE_CLIPPED or PROBE_RAW
// (an override to raw) entry. Plan mode encodes nothing. Returns the set's Quest bytes for the budget, the same in both.
Result<u64> run_probe_step(EmitRow& cpu, EmitRow& gpu, ConversionReport&, std::string_view subject, const ProbeStepInputs&);
// Budget cap application: drops leading levels of an encoded texture group; never re-encodes.
Status apply_texture_cap(EmitGroup&, u32 to_dim);

}  // namespace echo::quest
