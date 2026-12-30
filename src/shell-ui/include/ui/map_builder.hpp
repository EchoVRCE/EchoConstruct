#pragma once

// The MapBuilder the editor injects into EditorController: Export writes one .kfclvl from the open
// session, Play installs that same file and launches the game on it. echo_play's export bench calls
// export_session too, so the bench measures the path the Export button takes.

#include <echo/assembler/stock_files.hpp>
#include <filesystem>
#include <echo/scripting/event_registry.hpp>
#include <echo/assembler/canvas_stage.hpp>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <echo/assembler/bake_stage.hpp>
#include <echo/assembler/package.hpp>
#include <echo/bakes/bake_types.hpp>
#include <echo/assembler/script_stage.hpp>
#include <echo/scripting/stock_lift.hpp>
#include <echo/codecs/mesh_encoder.hpp>
#include <echo/distribution/play.hpp>
#include <echo/document-model/gameplay.hpp>
#include <echo/document-model/mode_spec.hpp>
#include <ui/game_rules.hpp>
#include <ui/file_edits.hpp>
#include <ui/controller.hpp>
#include <ui/custom_sounds.hpp>

namespace echo::bakes {
struct FingerprintMemo;
}

namespace echo::quest {
class StageTextureEncoder;
}

namespace echo::ui {

class BakeCache;

struct MapBuilderConfig {
    std::filesystem::path install_root;   // the game folder, holding bin\win10\echovr.exe
    std::string           author;
    // The level's compiled script graphs for a map name (S7). Empty = the map carries no scripts.
    std::function<Result<std::vector<CompiledScript>>(const model::Document&, std::string_view map_name)> scripts;
};
using ScriptProvider = decltype(MapBuilderConfig::scripts);

// The game the last Play started, for the Console panel to poll.
class PlayMonitor {
public:
    std::vector<dist::PlayEvent> poll();      // nothing when no game is running
    bool                         running() const;
    bool                         killed_for_network() const;   // the network guard closed the game
    bool                         network_guarded() const;      // false for the editor's own Play
    // Closes the game Play started and waits for its whole tree to end. False: it is still there after 10 s,
    // or the process is no longer the one Play started (GameProcess::kill), which is then left alone.
    bool                         stop();
    void                         watch(dist::PlayWatch);

private:
    std::optional<dist::PlayWatch> watch_;
};

// The assembled map, before it is written. `map` views this object's own storage: its resources
// view the package's bytes and the rule rows, its scripts view `scripts`. Those views survive a
// move; a copy would view the original's storage, so a BuiltMap cannot be copied.
struct BuiltMap {
    BuiltMap(Package sealed, std::vector<RulesRow> rows) : package(std::move(sealed)), rule_rows(std::move(rows)) {}
    BuiltMap(BuiltMap&&) noexcept = default;
    BuiltMap& operator=(BuiltMap&&) noexcept = default;
    BuiltMap(const BuiltMap&) = delete;
    BuiltMap& operator=(const BuiltMap&) = delete;
    std::vector<EditedCanvas> canvases;   // owns the bytes of the edited screen copies map.resources views
    std::vector<u8>           thumbnail_png;   // owns the picture map.thumbnail_png views
    std::vector<u8>           custom_bank;     // owns the bytes of the map's own sound bank row; empty with no project sounds

    Package                     package;
    std::vector<CompiledScript> scripts;
    std::vector<RulesRow>       rule_rows;
    dist::MapFile               map;
};

// What an export reads from the session, copied so an export can run on a worker thread while the
// editor goes on editing the live session.
// Whether a level's lighting can be baked at all: its unedited self passes the bake's gather (every
// texture decodes, the level has a lighting calibration). `reason` is the gather's refusal otherwise.
// `volumes`: an edited map of this level may bake its own irradiance volumes (its row in data/bake_level_verdicts.tsv, ui/level_verdicts.hpp).
// no_dxr: this PC cannot bake at all (no DXR 1.1 device); `reason` is then kNoRayTracingGpu.
struct BakeSupport { bool lighting{}; std::string reason; bool volumes{}; bool probes{}; bool no_dxr{}; };
inline constexpr std::string_view kNoRayTracingGpu = "this PC has no ray-tracing GPU";

// A read-only family layer the lighting bake traces as geometry (EditorSession::layers, bake toggle on),
// read through its own level's files (`carried`).
struct BakeLayer {
    u64                                    level{};
    std::string                            name;
    std::shared_ptr<const model::Document> doc;
    model::CarriedSet                      carried;
};

struct ExportSnapshot {
    model::Document       document;
    std::string           level;
    std::string           parent;
    model::CarriedSet     carried;
    std::filesystem::path corpus;
    NameTable             names;
    model::rules::Edits   rule_edits;
    // Bake state (BAKE design 4.6); ensure_bake decides from these what an export ships. It
    // fingerprints `document` itself, on its worker: Play and Export never hash on the UI thread.
    bakes::BakeState                           bake;
    std::optional<bakes::LightingFingerprints> stock_fingerprints;   // unset until BK9a caches the level's stock set
    std::shared_ptr<BakeCache>                 cache;
    kfclvl::EngineLimits                       engine_limits;
    // The level's authored graphs at the click: the export compiles the attached ones from these and
    // refuses a supplied module that was not built from them.
    std::shared_ptr<const script::GraphStore>  graphs;
    std::shared_ptr<const script::EventRegistry> events;   // the project's minted events at the click
    // The document `bake` was baked from; unset when every bound part is stock.
    std::optional<bakes::LightingFingerprints> bake_from;
    std::optional<BakeSupport>                 bake_support;   // unset: the export reads it itself when it matters
    // Bake with document.level.law: the lighting fit's unit-source bakes only. Every other bake, stock
    // level or custom map, uses the one global law, so no map carries lighting constants of its own.
    bool                                       bake_level_law{false};
    bakes::FinalQualitySetting                 bake_quality{};   // the project's; unused under bake_level_law
    model::mode::ModeSpec                      mode;
    bool                                       stock_scripts_only{};   // the rows run the game's scripts as they are (quest_pc_only.hpp)
    std::shared_ptr<const FileEdits>           file_edits;   // E5: the project's edited JSON files at the click
    // The editor's renames at the click, by nodeid, so refusals name an object as the Hierarchy does; null: none.
    std::shared_ptr<const std::unordered_map<u64, std::string>> actor_labels;
    // Only the lighting gather reads these (occluders, never receivers); the export ships `document` alone.
    std::vector<BakeLayer>                     bake_layers;
    u64                                        bake_layer_edits{};   // bake_layer_edits(session layers) at the click
    std::filesystem::path                      solved_lighting;      // the session's solved_lighting_file()
    std::string                                lighting_source;      // the session's lighting_source(); empty: `level`
    std::filesystem::path                      files_root;   // a Quest level's stage or level data; empty when read from the corpus
    // Encoding files_root's texture stand-ins (QOPEN P2): the build waits for it, and refuses stand-ins still listed.
    std::shared_ptr<const quest::StageTextureEncoder> quest_textures;
    CustomSoundSet                             custom_sounds;   // exported as the map's own bank
};
ExportSnapshot snapshot_for_export(const EditorSession&);

// What the export's first steps read, for a worker: `document` is a copy of the session's.
struct ExportCheckInput {
    std::shared_ptr<const model::Document> document;
    std::string                            level, parent, map_name;
    model::CarriedSet                      carried;
    std::filesystem::path                  corpus;
    std::shared_ptr<const NameTable>       names;
    model::rules::Edits                    rule_edits;
    std::shared_ptr<const FileEdits>       file_edits;
    std::filesystem::path                  files_root;
};
ExportCheckInput export_check_input(const EditorSession&, std::shared_ptr<const model::Document>);
// Why an export for PC or Quest would stop before its long work: it runs those very steps. Empty when it would not.
std::vector<Diagnostic> export_refusals(const ExportCheckInput&);
// QUEST.TEXTURES.PENDING when files_root still lists texture stand-ins, after waiting for the snapshot's encoder.
std::optional<Diagnostic> texture_stand_ins_left(const ExportSnapshot&);
// The same without waiting, for stand-ins nothing is compressing: no encoder, or one that has stopped.
std::optional<Diagnostic> texture_stand_ins_stuck(const ExportSnapshot&);
// bakes::fingerprints_of the document, with the layers' bake toggles (LightingFingerprints::layers).
bakes::LightingFingerprints lighting_fingerprints(const ExportSnapshot&);
bakes::LightingFingerprints lighting_fingerprints(const EditorSession&);
bakes::LightingFingerprints lighting_fingerprints(const EditorSession&, bakes::FingerprintMemo&);

// Collision size against the engine's per-thread scratch stack:
// stock mpl_arena_a's 141,193 BVH nodes run just under the 3 MB stack, and a rebuild with 1.88x
// the nodes overflowed it. A warning, with the thread_scratch_mb to ask for, once a map passes
// 1.1x stock and its request is below that.
inline constexpr std::size_t kStockArenaBvhNodes = 141193;
std::uint32_t suggested_thread_scratch_mb(std::size_t bvh_nodes);
std::optional<Diagnostic> collision_limit_warning(std::size_t bvh_nodes, const kfclvl::EngineLimits& requested);

// One edit of an Engine limits field. 0 is the game's own size; a value from 1 up to the game's own
// would change nothing, so it is refused with a sentence and the field keeps its value; anything
// above the ceiling is capped. `unit` is appended to numbers in the sentence (" MB" or "").
struct EngineLimitEdit {
    std::uint32_t value;
    std::string   refusal;
};
EngineLimitEdit engine_limit_edit(std::uint32_t current, long long typed, std::uint32_t stock, std::uint32_t ceiling,
                                  std::string_view unit);
// What a stored value does: "stock (no change)" at or below the game's own, else what it raises from.
std::string engine_limit_status(std::uint32_t value, std::uint32_t stock, std::string_view unit);

// Assembles the open level as the map options.map_name, or the level's own name when that is
// empty. A stock level exported under its own name overrides the stock keys; under a new name it is
// re-keyed to that name (X7) and every row is an add, as is every row of a new level. A stock level
// always ships its carried files; a reopened project, which has no import report, re-derives them
// from the corpus.
// The mode a copy of stock `level` (under `parent`) plays by its family: mpl_arena_* is arena, mpl_combat_* and
// anything under mpl_combat_war_room is combat, mpl_lobby_* is social; nullopt for any other level.
std::optional<model::gameplay::Mode> stock_family_mode(std::string_view level, std::string_view parent);
// The gametype a map lists when the export names none: the project's chosen mode, else its stock source's
// family (stock_family_mode), else the mode its content implies; a stored gametype wins over the mode's own.
std::string default_gametype(const model::Document&, std::string_view level, std::string_view parent);

// The actor that holds the CJsonConfigCR row registering the map's own rules file: the first top-level actor by
// nodeid. When every actor has a parent, the first actor by nodeid, with a RULES.EXPORT.NO_OWNER Warning; it refuses
// only for a level with no actor. Under --mutant no-owner-refuse the fallback refuses, as export used to.
Result<ActorId> rules_owner(const model::Document&);

// A movable whose physics row takes its model's body (movable_bodies), and whether the built package carries and lists
// that body. An unlisted one is an EXP.PHYSICS.NO_BODY Warning (the object loads and is not solid); a listed one the
// package lacks refuses. Under --mutant no-body-refuse the unlisted one refuses too, as export used to.
struct MovableBodyShipped {
    std::string actor;
    u64         name{};
    u64         mesh{};
    bool        shipped{};
    bool        listed{};
};
std::vector<Diagnostic> movable_body_findings(std::span<const MovableBodyShipped>);

Result<BuiltMap> build_map_file(const EditorSession&, const ExportOptions&, std::string_view author,
                                const ScriptProvider& scripts = {});

// The combat sub-mode an objective kit makes a map run: "capture_point" for combat_capture_point,
// "payload" for combat_payload, "" for any other kit.
std::string_view submode_of_kit(std::string_view kit_key) noexcept;
// The sub-mode of the map's objective kit (LevelFacts::kits), "" when it has none. Export writes it as the
// manifest's submode when ExportOptions::submode is empty, so the loader runs it under the map's own name.
std::string_view combat_submode(const model::Document&) noexcept;

// A member of a custom host family (ui::HostCopyPlan): stock level `stock` imported from `base`'s corpus and
// built as options.map_name with options.level_renames, so the copy names the family's copies, never stock.
// A stock script the member runs that names another family level (b2's loader) is recompiled, not carried: its
// lifted graph, once the recompile oracle has verified it, joins the copy as graph family_loader_graph(asset) with
// each family level name retyped to the copy's (script::rename_symbol_literals), and the copy's rows run that graph,
// built under the copy's own script identity. Stock keeps its own script. A script that does not lift whole or
// does not recompile equivalently refuses the copy (UI.EXPORT.HOST_COPY_STOCK_REF), and with no script compiler to
// verify and build it the copy is refused as needing one (UI.EXPORT.HOST_COPY_NEEDS_COMPILER).
Result<BuiltMap> build_family_copy(const ExportSnapshot& base, std::string_view stock, const ExportOptions& options,
                                   std::string_view author);
// build_family_copy's parts: the member's own snapshot (imported, its loaders recompiled) and the map built from
// exactly that snapshot, so a Quest export of the copy plans and converts the copy, not the main map.
struct FamilyCopy {
    ExportSnapshot snapshot;
    BuiltMap       built;   // build_map_file(snapshot, options, author)
};
Result<FamilyCopy> build_family_copy_parts(const ExportSnapshot& base, std::string_view stock, const ExportOptions& options,
                                           std::string_view author);

// A copy of stock level `level` named `map_name` whose scripts stream sub-levels (level_session_roles.tsv: a sublevel
// that `level` loads or hosts) ships each as a copy of its own: {level -> map_name}, then each sub-level -> its copy's name,
// <map_name> plus what follows `level` in the sub-level's name, else <map_name>_<sub-level>. As
// ExportOptions::level_renames the copy's script immediates name the copies, and build_family_copy builds each
// sub-level's copy under the map. Empty under the stock name or when `level` streams nothing.
std::vector<std::pair<std::string, std::string>> stock_copy_renames(std::string_view level, std::string_view map_name);

// What Play and Export of `doc`, made from stock level `level` and shipped as `map_name`, rename and ship: the
// stock_copy_renames, except that a blank map (codecs::stock_world_removed) ships no copy of the level's sub-levels
// and keeps only its own rename. The editor shows a renamed map's sub-levels from this same list
// (EditorSession::loaded_children), so the two cannot disagree.
std::vector<std::pair<std::string, std::string>> shipped_level_renames(const model::Document& doc, std::string_view level,
                                                                       std::string_view map_name);

std::string family_loader_graph(u64 asset);

// Whether script DLL bytes name a level by hash: as a whole little-endian u64, or as its two 32-bit halves a few
// instructions apart (x64 code may store a 64-bit constant as two dword moves). The residue guard and the loader
// classifiers ask this, so a stock family name left in split form still counts as left.
bool script_names_level(std::span<const u8> dll, u64 level_hash);

// The lift of a stock script as the editability ruling decides it; nullopt while that answer is still pending.
using LoaderLift = std::function<std::optional<script::StockLift>(u64 asset)>;

// A stock script a custom copy of a host must rebuild with the copies' names: `runner` (the host or one of its
// sub-levels) runs it, and it names `names`, another level of the family, by hash.
struct HostCopyScript {
    std::string runner;
    u64         asset{};
    std::string names;
};

// Every such script of `host`'s family, each asset once, read from the CScriptCR rows in `corpus`.
// UI.EXPORT.HOST_COPY_UNCHECKED when the scripts cannot be read.
Result<std::vector<HostCopyScript>> host_copy_scripts(const std::filesystem::path& corpus, std::string_view host);

// Why a custom copy of stock host `host` cannot work, nullopt when it can: a stock script that the host or one of its
// sub-levels runs (their CScriptCR rows in `corpus`) names another level of the family by hash, and `lift` says it
// cannot be recompiled with the copies' names: it does not lift whole or does not recompile equivalently
// (UI.EXPORT.HOST_COPY_STOCK_REF), or no compiler is installed to verify it (UI.EXPORT.HOST_COPY_NEEDS_COMPILER).
// UI.EXPORT.HOST_COPY_UNCHECKED when the scripts cannot be read; UI.EXPORT.HOST_COPY_CHECKING (a warning) while a
// lift is pending. This one reads only the corpus, for the New Map wizard's default and for Play before it exports
// anything; build_family_copy decides again on the documents it builds. Without `lift` it waits for
// lift_stock_script_now.
std::optional<Diagnostic> host_copy_script_refusal(const std::filesystem::path& corpus, std::string_view host, const LoaderLift& lift = {});

// build_map_file, then writes options.output.
Result<std::filesystem::path> export_session(const EditorSession&, const ExportOptions&, std::string_view author,
                                             const ScriptProvider& scripts = {});

Result<BuiltMap>              build_map_file(const ExportSnapshot&, const ExportOptions&, std::string_view author,
                                             const ScriptProvider& scripts = {});
// The same, shipping `bake` (BAKE design 4.7): its files replace the carried lighting and reflection
// files, placement binds its charts, and its load-list rows go through extend_load_list.
Result<BuiltMap>              build_map_file(const ExportSnapshot&, const ExportOptions&, std::string_view author,
                                             const ScriptProvider& scripts, const BakeStageInput& bake);
Result<std::filesystem::path> export_session(const ExportSnapshot&, const ExportOptions&, std::string_view author,
                                             const ScriptProvider& scripts = {});

// The PC script stage's input for `doc` exported as `name`, exactly as the export compiles it (the Quest script step
// regenerates each graph's TU from it). It points at `doc` and the snapshot's graphs: both must outlive it.
Result<ScriptStageInput> export_script_stage_input(const ExportSnapshot&, const model::Document& doc, const std::string& name);

MapBuilder make_map_builder(MapBuilderConfig);

// The resource names under a corpus's type directories: a `0x...` stem is the name, any other stem
// is hashed. Each directory is read on first ask.
class CorpusNames {
public:
    explicit CorpusNames(std::vector<std::filesystem::path> roots) : roots_(std::move(roots)) {}
    bool has(std::string_view type, u64 name);

private:
    std::vector<std::filesystem::path>                        roots_;
    std::unordered_map<std::string, std::unordered_set<u64>> dirs_;
};

// Whether a resource of type `type` (its type name) named `name` reaches the game.
using ResourceAvailable = std::function<bool(std::string_view type, u64 name)>;

// One model and what CGInstancedModel::Load needs of it.
struct ModelLoadCheck {
    u64                                model{};
    codecs::ModelLoadFacts             facts;
    std::vector<std::pair<u64, float>> streaming;   // texture, scale
};

// A model loads when its header's indices are in range, +864 is -1 or a lightmap that is
// available, every material symbol is available, every static-instance asset row that places it
// declares its shaderset count (the engine hard-errors otherwise), and its same-named
// CGTextureStreamingResourceWin10 is model-shaped and lists only available textures.
// How an export refusal names a model ("model 'crate'", "the model of 'Door 2'") or a material ("'rust'") to the
// user. An empty function or result falls back to id_name: a known name, else "unnamed model #n", never hex.
struct ExportLabels {
    std::function<std::string(u64)> model;
    std::function<std::string(u64)> material;
};
// The labeler's phrase for a model, lower case ("model 'crate'"); id_name's name when the labeler names nothing.
std::string model_label(const ExportLabels&, u64 model);
// The material stage has no name table, so it words MAT.BASE.CARRIED and TEX.TINT.STALE_BASE with plain nouns.
// This names the material, its game material and each changed texture through `labels`; other findings pass unchanged.
std::vector<Diagnostic> name_material_notices(std::span<const Diagnostic>, const model::Document&, const ExportLabels&,
                                              const StockFileFetch& game_files);
Result<ModelLoadCheck> check_model_load(u64 model, std::span<const u8> header, std::optional<std::span<const u8>> streaming,
                                        std::span<const u32> si_shaderset_rows, const ResourceAvailable& available,
                                        const ExportLabels& labels = {});

// check_model_load over every model the package ships, each of which a static-instance row in the
// package must place; build_map_file refuses the export on any failure.
Result<std::vector<ModelLoadCheck>> check_exported_models(const Package&, const std::filesystem::path& corpus,
                                                          const ExportLabels& labels = {});

// The models a CInstanceModelCRWin10 table's rows draw (movable objects), by asset name, in row order.
// CBaseInstanceModelCS::LoadAssets loads each by name, so each must ship with the map or be the game's.
Result<std::vector<u64>> instance_model_table_models(std::span<const u8> table);

// EXPORT.SI.LIGHTMAP_PAGE (also run by check_exported_models) over a map extracted into a corpus-shaped
// tree: each static-instance table under roots[0], its CGLightMap and textures looked up in `roots` in order.
// A tree with no static-instance table is refused: a mistyped root must not read as a pass.
struct LightmapPageSweep {
    std::size_t             tables{};
    std::vector<Diagnostic> refusals;
};
LightmapPageSweep check_extracted_lightmap_pages(std::span<const std::filesystem::path> roots);

}  // namespace echo::ui
