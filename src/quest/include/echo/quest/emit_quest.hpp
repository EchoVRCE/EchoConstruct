#pragma once
// The Quest export's emitter seam (QUEST_EXPORT_DESIGN §12.1). P1 implements emit_quest and predict_component;
// P7 implements the census and the ledger TSV, so the ledger is checked by code the emitter's author did not write.
#include <atomic>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

#include <echo/quest/apply_overrides.hpp>
#include <echo/quest/budget.hpp>
#include <echo/quest/closure.hpp>
#include <echo/quest/quest_stage.hpp>
#include <echo/quest/report.hpp>
#include <echo/quest/rules.hpp>
#include <echo/quest/steps_carry.hpp>
#include <echo/quest/steps_graphics.hpp>
#include <echo/quest/steps_material.hpp>

namespace echo::quest {

struct QuestExportContext;   // export_context.hpp
struct QuestScriptModule;    // steps_script.hpp

using IndexEntry = Package::IndexEntry;

class SpilledRows;   // emit_quest.cpp
// A Quest level's sealed rows, in index order like a Package's. Held in memory, or (QuestEmitOptions::spill_dir) in a
// delete-on-close file mapped read-only, so a family's levels hold no row bytes while they wait for the writers.
class QuestPackage {
public:
    QuestPackage(Package in_memory) : memory_(std::move(in_memory)) {}
    QuestPackage(std::vector<IndexEntry> index, std::shared_ptr<const SpilledRows> rows);
    std::span<const IndexEntry> index() const noexcept;
    std::span<const u8>         bytes() const noexcept;

private:
    std::optional<Package>             memory_;
    std::vector<IndexEntry>            index_;
    std::shared_ptr<const SpilledRows> spilled_;
};

// Every seam function that is not built yet refuses with this code (Blocking), naming itself and its packet.
inline constexpr std::string_view kNotBuilt = "QUEST.EMIT.NOT_BUILT";

enum class EmitMode : u8 { Full, Plan };   // Plan: decisions and entries only; no encode, no simplify, no package bytes
enum class EmitPhase : u8 { Context, Scripts, Textures, Converting, Packaging, Done, Merging };
struct QuestEmitProgress {                 // written by the worker, read by the UI
    std::atomic<u8>   phase{0};            // an EmitPhase
    std::atomic<u32>  textures_total{0}, textures_done{0}, textures_cached{0};
    std::atomic<bool> cancel{false};       // set by the UI; the worker refuses kEmitCancelled at its next check
};
inline constexpr std::string_view kEmitCancelled = "QUEST.EXPORT.CANCELLED";

enum class LedgerOutcome : u8 { Same, Native, Converted, Dropped, Override, Reference, Produced };
struct LedgerRow {                         // one per input key (PC package row or carry item), Win10 identity
    u64           type{}, name{};
    Family        family{};
    LedgerOutcome outcome{};
    std::string   rule;                    // empty for plain Same / Native / Reference
    std::vector<AssetKey> outputs;         // Android keys written or pointed at; required for Converted and Produced
    std::string   cause;                   // Produced: "F15" | "AS_DYNAMIC" | "SCRIPT" | "STANDIN" | "MERGE" | "COPY"
};
struct MapRow {   // a PC map row written beside the package (map_builder: BuiltMap::rule_rows)
    u64                 type{}, name{};
    std::span<const u8> bytes;
};
struct QuestEmitInput {
    const Package&                     pc;                 // sealed PC package (override-applied document)
    std::span<const AssetKey>          load_list;          // the level's exported list (Win10 keys)
    std::span<const ParentArchive>     chain;              // roster parent chain
    std::string                        level_name;         // subject for level-wide entries
    std::string                        quest_level_name;   // the name the Quest package registers
    const QuestExportPlan&             plan;               // plan_platform_export result
    std::span<const QuestScriptModule> scripts;            // C4 output; replaces the PC script rows
    std::span<const NativeOriginal>    natives;            // Quest-opened levels; empty otherwise
    std::span<const ProjectBank>       project_banks = {}; // the project's custom sound banks
    TargetRuntime                      runtime = TargetRuntime::Stock;   // JobRequest::quest_runtime
    // Display only: the shown name of a row-name hash (the editor's name table), "" when unknown. Report and stop
    // subjects use it and fall back to the hex id; no output byte depends on it.
    std::function<std::string(u64)>    name_of = {};
    std::span<const MapRow>            map_rows = {};      // the map's rules files; converted as package rows
    std::span<const ScriptObjectRow>   script_objects = {};   // script_object_rows: a fallback material names them (§17.3)
    std::span<const u64>               script_lights = {};    // script_light_ids, sorted: the light cap keeps them after own lights (§17.1)
    // A host family's level: its levels share one Quest map, so a material they share must convert to the same bytes in
    // each. Its step then sees every PC stock draw of the material beside the level's own, not only the level's own.
    bool                               family_level = false;
    // The stock levels that Quest map is made of; empty: unknown, and the draws of every stock level count.
    std::span<const std::string>       family_levels = {};
    // What the map's levels exported before this one did to their textures; this level does the same to those it shares.
    const ShippedTextures*             shipped_textures = nullptr;
    // Those levels' models and materials. The map file holds one of each, so this level may not point its own at other files.
    const std::unordered_set<u64>*     shipped_names = nullptr;
    u64                                shipped_fixed_bytes{};   // those levels' probe sets and models
    std::span<const LevelDemand>       later_levels = {};       // the map's levels exported after this one
    // The map goes online, where no game file and no copy of one may be uploaded: it draws the Quest game's own materials
    // and pictures as they are, also where a copy would look closer to PC or take less memory.
    bool                               uploaded = false;
};
class QuestEncodeCache;
struct QuestEmitOptions {
    EmitMode           mode = EmitMode::Full;
    unsigned           texture_workers = 0;   // 0: C3's memory-bounded default
    QuestEmitProgress* progress = nullptr;
    QuestEncodeCache*  texture_cache = nullptr;   // encoded textures by source bytes; null encodes every texture again
    // Where a Full export writes the level's sealed rows (a delete-on-close file per level); empty keeps them in memory.
    std::filesystem::path spill_dir;
};
struct LevelCost {   // what the level weighs as exported
    BudgetPlan            plan;
    std::vector<CostItem> textures, models;   // the heaviest: bytes, triangles
};
struct QuestEmitOutput {
    QuestPackage            package;                 // Android types; empty in Plan mode
    std::vector<LedgerRow>  ledger;                  // sorted by (type, name)
    std::vector<AssetKey>   quest_load_list;         // Android keys, for the writer
    std::vector<std::pair<AssetKey, AssetKey>> stock_replaced;   // (stock key, our row) for the headset form
    ShippedTextures         textures;                // every texture this level ships, by Win10 key
    LevelCost               cost;
    LevelDemand             demand;                  // Plan mode: what the level will hold, unfitted; its shared_names in every mode
};
// Refuses (hard stop in `report`, Blocking status): NO_RULE, NO_SWAP, CENSUS, TOO_LARGE, REPORT.DEFECT, CANCELLED, SPILL, and
// QUEST.EMIT.SOUND_ID (a project sound shares an id with the Quest stock banks; fixed by Regenerate sound ids).
// Names the report's ids through QuestEmitInput::name_of, then calls report.assign_ids() before returning.
Result<QuestEmitOutput> emit_quest(const QuestEmitInput&, const QuestExportContext&, const QuestEmitOptions&,
                                   ConversionReport&);

// What a stock PC level will hold on Quest, measured without encoding or writing anything. Nullopt when it can't be read.
std::optional<LevelDemand> stock_level_demand(const QuestExportContext&, const std::string& level, QuestEmitProgress* progress = nullptr);

// V6, the census (P7 implements it; P1 does not). `pc_index` and `carry` are derived by the caller independently of
// the emitter (the sealed PC package's index; plan_carry recomputed); `quest_index` is decoded from the written manifest.
struct CensusInput {
    std::span<const IndexEntry> pc_index;      // Win10 keys
    const CarryPlan&            carry;
    std::span<const AssetKey>   quest_index;   // Android keys of our rows plus the repointed stock keys
    std::span<const LedgerRow>  ledger;
    const ConversionReport&     report;
    const QuestPresence&        presence;
    AssetKey                    level_row;     // the Win10 key level-wide entries carry
    // F1: the census walks pc_graph's closure of every map root itself, so a plan_carry fault cannot hide project
    // content left as Reference. Null skips that check.
    const AssetGraph*           pc_graph = nullptr;
    std::span<const AssetKey>   map_roots;     // the map's own list: the exported load list and the PC-only parents' entries
    std::span<const std::pair<u64, u64>> level_names{};   // PC level -> the name its rows have in the written file
};
std::vector<std::string> census_export(const CensusInput&);   // one line per defect; empty = clean
std::string                    ledger_tsv(std::span<const LedgerRow>);   // quest_ledger.tsv, sorted
Result<std::vector<LedgerRow>> parse_ledger_tsv(std::string_view);       // refuses any line ledger_tsv cannot write

// Cheap per-component prediction for Inspector chips (no export).
enum class Predicted : u8 { Kept, ReducedOrDropped, Dropped, Unverified };
Predicted predict_component(u64 win10_type, const GraphicsPolicy&) noexcept;

// The Quest twin of a Win10 type, the one answer the emitter writes by and the census checks against.
// android_type: its platform swap row (the type table, else the sidecar table; their Win10 hashes never meet).
// quest_type: android_type, else the derived type rad_hash(<name>Android) the export carries a row under: an F2 type
// the Quest game reads with the PC data layout, or an F3 combat type (only nevr keeps those rows). Nullopt: no twin.
namespace emit {
std::optional<u64> android_type(u64 win10_type) noexcept;
std::optional<u64> quest_type(u64 win10_type) noexcept;
}  // namespace emit

}  // namespace echo::quest
