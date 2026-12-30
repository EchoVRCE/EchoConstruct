#pragma once
// The emitter's internal stages (QUEST_EXPORT_DESIGN §4 C1), shared by emit_quest.cpp, emit_writer.cpp and
// steps_geometry.cpp and driven one by one by quest_emit_tests. Not a public header.
#include <map>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include <echo/quest/apply_overrides.hpp>
#include <echo/quest/budget.hpp>
#include <echo/quest/closure.hpp>
#include <echo/quest/combat_port.hpp>
#include <echo/quest/draw_rows.hpp>
#include <echo/quest/emit_quest.hpp>
#include <echo/quest/export_context.hpp>
#include <echo/quest/quest_stage.hpp>
#include <echo/quest/row_source.hpp>
#include <echo/quest/steps_carry.hpp>
#include <echo/quest/steps_material.hpp>
#include <echo/quest/steps_texture.hpp>

namespace echo::quest::emit {

// A CPU row and its sidecars of one family, as the PC package (or the carry) gave them. Rows keep Win10 types until
// the final retype; `quest_rows` are already Android (natives, script modules, stand-ins) and are written as they are.
struct Unit {
    Family                family{};
    EmitGroup             rows;
    std::vector<AssetKey> inputs;          // the Win10 keys the unit started with
    bool                  carried{};       // read from the PC stock by the carry, not from the package
    bool                  native{};        // every row replaced by its Quest original
    bool                  reference{};     // nothing written: the Quest stock already holds it
    std::vector<EmitRow>  quest_rows;
    std::string           cause;           // why quest_rows / new rows exist: "AS_DYNAMIC" | "SCRIPT" | "STANDIN" | "F15"
    LedgerOutcome         changed{LedgerOutcome::Same};   // set by a stage that rewrote a kept row without an entry of its own
    std::string           changed_rule;
    std::optional<AssetKey> folded_into;   // a streamed level (RawTexturePackfile): the texture whose PC header names it
};

const FamilyType*  family_type_row(u64 win10_type) noexcept;   // the type's first quest_family_types() row, or null
bool               is_sidecar_type(u64 win10_type) noexcept;
// A type no Quest game file names (no Android swap row) whose rows the export leaves out instead of stopping: every
// such type of any family, except an F3 combat type under nevr (written as its derived type). F2 and F3 rows leave in
// their carry rules (QS.F2.PC_ONLY, QS.F3.NEEDS_NEVR), every other one in leave_out_typeless (QS.TYPE.PC_ONLY). The
// preflight predicts with the same call, so the two agree.
bool               left_out_of_quest(u64 win10_type, TargetRuntime) noexcept;
// Why a left-out type is missing on Quest, in plain words with its real name (the report entry's and the preflight's).
std::string        left_out_reason(u64 win10_type);
// Removes every row left_out_of_quest names, with its GPU sidecar, each with a QS.TYPE.PC_ONLY Dropped entry, so no
// row reaches the F15 rebuild or the retype without a Quest type.
Status             leave_out_typeless(std::vector<Unit>&, TargetRuntime, ConversionReport&, std::string_view level_subject);
// The game loads every script a CScriptCR row names while it starts a level. One it cannot find ends the load ("Failed to
// load level"), so rows whose script `on_quest` does not know leave the table.
Status             leave_out_missing_script_rows(std::vector<Unit>&, const std::function<bool(u64 script)>& on_quest);
// A shader file the map brings holds PC code, which a headset cannot run: none is written (QS.MAT.PC_SHADER).
Status             leave_out_shaders(std::vector<Unit>&, ConversionReport&, const std::function<std::string(u64)>& name_of);
// quest_type (emit_quest.hpp) answers with a derived type, rad_hash(<name>Android): the derivation every swap row
// follows, which no Quest file confirms.
bool               quest_type_derived(u64 win10_type) noexcept;
u64                win10_type(std::string_view census_name) noexcept;   // CPU hash; 0 when the census lacks it
// The unit's first CPU row (else its first input) as row_label() gives it.
std::string        subject_of(const Unit&, const std::function<std::string(u64)>& name_of);
// "<census type> '<name>'", or the hex id when `name_of` is empty or gives no name.
std::string        row_label(u64 type, u64 name, const std::function<std::string(u64)>& name_of);
// emit_quest's last step on every path: the report's ids named through `name_of`, then assign_ids().
void               finish_report(ConversionReport&, const std::function<std::string(u64)>& name_of);
// One F8, F11 or F12 unit. A level's lightmap and probe set share the level's name, so a unit can hold both: the
// probe set and its sidecar take the probe step, every other row the small-diff steps. A set the probe step cannot
// take is kept as the PC game has it, with a QS.KEEP_PC_ROW entry giving the reason. Returns the probe set's bytes.
Result<u64>        run_small_diff_unit(Unit&, const EmitContext&, ConversionReport&, const ProbeStepInputs&,
                                   const std::function<std::string(u64)>& name_of);

// The carry items outside the package, read from the PC stock. Same and Converted items become units; one whose row the PC
// game files cannot give back is left out (Dropped, rule QS.CARRY.UNREADABLE) with its own report entry, never a stop.
struct CarriedRows {
    std::vector<CarryItem>       reported;     // `items` in order minus the left-out ones: report_carry's input
    std::vector<Unit>            units;        // one per readable Same or Converted item
    std::vector<CarryItem>       left_out;     // the unreadable items, now Dropped with QS.CARRY.UNREADABLE
    std::vector<ConversionEntry> unreadable;   // their entries, in the same order
};
Result<CarriedRows> read_carry(std::span<const CarryItem> items, const RowSource& pc, const std::function<std::string(u64)>& name_of);

// Rows grouped by name, then split by family. A type with no family is QUEST.EMIT.NO_RULE.
Result<std::vector<Unit>> group_rows(std::vector<EmitRow> rows);

// §4 C1 step 4: native-eligible families and types (component tables are re-derived every export).
bool native_eligible(Family, u64 win10_type) noexcept;
// Replaces every eligible unit whose rows all match a NativeOriginal by sha256; returns how many.
std::size_t apply_natives(std::vector<Unit>&, std::span<const NativeOriginal>);

// F1: an unverified entry per E1 row and one QS.COSMETIC.UNVERIFIED per cosmetic record.
Status run_f1(const Unit&, const TypeClassTable&, ConversionReport&, const std::function<std::string(u64)>& name_of);
// F2/F3/F5s/F13/F14; F3 asks `ports` first.
Status run_carry_family(Unit&, const EmitContext&, ConversionReport&, const CarryInputs&, const CombatPortRegistry& ports,
                        const std::function<std::string(u64)>& name_of);
// The project's bank rows, as the PC map writes them beside its package, appended to the package rows so F13 carries
// them (QS.AUDIO.PROJECT_SOUND); a bank already among `rows` or with no bytes is skipped.
void add_project_bank_rows(std::vector<EmitRow>& rows, std::span<const ProjectBank>);
// plan_carry's rules for this export: the project's banks are PROJECT_SOUND, not stock banks to swap or drop.
CarryRules project_carry_rules(std::span<const ProjectBank>);

// texture_use.cpp
using ShadersetsOf = std::unordered_map<u64, std::unordered_set<u64>>;   // by material: the Quest shadersets that draw it
struct TextureUseInput {
    std::span<const Unit>      units;     // materials already converted, textures not yet
    std::span<const CarryItem> outside;   // carry items the export writes nothing for
    const RowSource&           pc;
    const RowSource&           quest;
    const ShadersetsOf&        shadersets_of;
    const std::unordered_set<u64>& undrawn;   // materials the level's models list and no mesh of the level uses
    std::span<const std::string>   stock_levels = {};   // the stock levels the map is made of
};
struct TextureUses {
    std::unordered_map<u64, TextureUse> used;             // each written texture something on the Quest map shows, at its most protected use
    std::unordered_set<u64>             unused;           // written textures only the PC map shows
    std::unordered_set<u64>             stock;            // textures the Quest stock holds that a shader of the level reads
    std::unordered_set<u64>             unread_stock;     // Quest's own textures only inputs no shader of the level reads name
    std::unordered_map<u64, float>      smallest_scale;   // by texture: a streaming scale's root is the metres one UV unit covers
    std::unordered_map<u64, u32>        lightmap_sets;    // by light map: how many surfaces' worth of slices it holds
};
// A PC material binds textures its Quest shader never reads, and particles and decals stay behind on PC, so a load list
// names many textures the Quest map has no use for. The stock Quest levels leave theirs out the same way.
TextureUses      read_texture_uses(const TextureUseInput&);
// The textures a material binds that no shader the level draws it with reads.
std::unordered_set<u64> pictures_not_read(const std::vector<u8>& material, u64 name, const RowSource& quest, const ShadersetsOf&);
std::vector<u64> streamed_levels_of(std::span<const u8> pc_texture_header);

// picture_copies.cpp
struct PictureCopies {
    std::vector<AssetKey>        converted;     // the copied textures: in the units as PC rows, for the texture step
    std::vector<AssetKey>        listed;        // everything the copies add to the load list
    std::set<AssetKey>           replaced;      // the Quest game's own rows this level no longer loads
    std::unordered_map<u64, u64> original_of;   // by copied texture, streamed level or material
    u64 original(u64 name) const {
        const auto at = original_of.find(name);
        return at == original_of.end() ? name : at->second;
    }
};
// A copied picture's streamed levels get names of their own, since the Quest game's picture streams from the old ones.
// The same names every time; the result holds the old name by the new one.
std::unordered_map<u64, u64> rename_streamed_levels(std::vector<u8>& pc_texture_header);
// Is a PC picture the same colour all over? The game's are 16 px, so a picture of more than 64 px counts as not.
bool one_colour_picture(const std::vector<u8>& pc_header, const std::vector<u8>& pc_pixels);
// The mean light of a PC picture; nullopt for one that can't be read.
std::optional<std::array<f32, 3>> mean_colour(const std::vector<u8>& pc_header, const std::vector<u8>& pc_pixels);
// Gives the materials only the map's own meshes draw, and that hold pictures of 2048 px or more of the Quest game's own, a copy
// with copied pictures, and points those meshes at it. What the models and materials in `elsewhere` name stays: the map's
// other levels ship them too, and the map file holds one of each.
Result<PictureCopies> copy_large_pictures(std::vector<Unit>&, std::span<const CarryItem> outside, const RowSource& pc, const RowSource& quest,
                                          const std::set<AssetKey>& parent_assets, const ShadersetsOf& shadersets_of = {}, const std::unordered_set<u64>& elsewhere = {});

// lightmap_facing.cpp
// For every light map with four slices a set, from the meshes the PC map shows it on.
std::unordered_map<u64, LightMapFacing> light_map_facing(std::span<const Unit>, const RowSource& pc);

// steps_geometry.cpp
struct StaticModel {
    u64      model{};
    Symbol64 instance{};
};
// (actor, CStaticInstanceModelCR row) -> its model, from the level's table.
std::unordered_map<u64, std::unordered_map<u32, StaticModel>> static_models(std::span<const Unit>);
std::vector<ActorModel> actor_models(std::span<const Unit>);
// The model rows a ReplaceAsset override needs, so the carry brings stock ones in.
std::vector<AssetKey> replacement_keys(std::span<const Unit>, const QuestExportPlan&);
// ReplaceAsset on CModelCR / CInstanceModelCR records and the AS_DYNAMIC CModelCR records.
Status apply_model_rows(std::vector<Unit>&, std::span<const DynamicPlacement>, const QuestExportPlan&, ConversionReport&);
std::vector<BudgetMesh> budget_meshes(std::span<const Unit>);

// draw_rows.cpp
struct DrawSwitch {
    codecs::ShadersetRowKey row;
    u64                     scene_material{};   // in a scene, the material to name instead; 0 keeps it
};
using RowSwitch = std::function<std::optional<DrawSwitch>(const DrawRow&)>;
// Every row the written units draw with; one `visit` answers with a switch draws with that from then on.
Status visit_draw_rows(std::vector<Unit>&, const RowSource* pc_stock, const RowSwitch& visit);
// The written models name other materials: `to` holds the new one by model and old material.
Status switch_model_materials(std::vector<Unit>&, const std::map<std::pair<u64, u64>, u64>& to);

// emit_writer.cpp
// F15: every load list and the component space rebuilt from what survived; `dropped` leaves every list, and so does
// a stock reference with no Quest type (QS.TYPE.PC_ONLY).
struct PackagingResult {
    std::vector<AssetKey> quest_load_list;   // Android keys
};
// `stock_rows`: textures the Quest stock holds that the level's Quest materials bind, and shaders they draw with; a list
// that misses one gains it, as a stock Quest level lists every texture and shader its materials use.
Result<PackagingResult> rebuild_packaging(std::vector<Unit>&, const std::set<AssetKey>& dropped, ConversionReport&,
                                          std::string_view level_subject, std::span<const AssetKey> stock_rows = {});
// The export check wants an entry for every row left out, but a step names only the main one. Its GPU sidecar, or a
// script's module, gets the same entry here. A row no entry speaks for stays unnamed, and build_ledger refuses it.
Status             report_left_out_companions(std::span<const Unit>, const std::set<AssetKey>& written, ConversionReport&);
// The ledger, one row per input key plus one per produced row. A key that left the output with no report entry
// is a silent drop: QUEST.EMIT.REPORT.DEFECT.
struct LedgerFacts {
    std::function<bool(const EmitRow&)> rewritten;   // whether a kept row's bytes changed, so it is Converted and not Same; none: no row's did
    std::set<AssetKey>                  copies;      // the map's own copies of Quest pictures: units hold them as inputs, no PC file has them
};
Result<std::vector<LedgerRow>> build_ledger(std::span<const Unit>, std::span<const CarryItem> outside_package,
                                            const ConversionReport&, const LedgerFacts& = {});
// Every surviving row as its Quest type; QUEST.EMIT.NO_SWAP for a type that has none (leave_out_typeless leaves none).
// Takes the units so their row bytes move instead of being copied: a level's rows can be gigabytes.
Result<std::vector<EmitRow>> retype_units(std::vector<Unit> units);

}  // namespace echo::quest::emit
