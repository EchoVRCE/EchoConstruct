#pragma once
// Preflight: what Play or Export would stop on or warn about, gathered before either runs, each finding
// under the code the late check uses and, where a fix is safe, a one-click fix applied as one undoable
// edit. ImGui-free: the Validation panel, the Play/Export gate and the MCP validate tool all read this.
// It never re-implements a check: the level validator, the export's script and mode checks and the bake
// state are its sources; it only adds the stock census's required components per object kind.
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <echo/assembler/script_stage.hpp>
#include <echo/assembler/visibility_policy.hpp>
#include <echo/document-model/validate.hpp>
#include <echo_contracts.hpp>
#include <ui/controller.hpp>
#include <ui/material_api.hpp>
#include <ui/project_assets.hpp>
#include <ui/screen_kinds.hpp>

namespace echo::script { class GraphStore; struct ToolchainReport; }
namespace echo { struct VisShipReport; }
namespace echo::ui { struct ProducerContext; }

namespace echo::ui {

enum class PreflightIntent : u8 { Play, Export };

enum class PreflightFix : u8 { None, AddSpawns, RestoreKit, AddComponents, PropCollision, ReloadTexture, DeleteUnusedMaterials, AudioDistance,
                                 BuildModeGraph, UnbuildModeGraph, RemovePart, GateGraph, MoveToTop, GiveFreeSpawnIds, SendEvent,
                                 VisMakeAlways, VisTieNewZone, VisSwitchToRules, VisSeeZone, VisResetSees, VisAddZone,
                                 RemoveScriptNode, MakeMovable, RestoreTemplate, UseLitShader, UseTextureAlpha, UseFileValues, MakeMatte, DriveMover,
                                 InstallCompiler,
                                 // W3 (WAVE3 3.2): run by the handler the owning packet registers (fix_registry.hpp)
                                 AddDiscSpawn, AddGoals, AddCartPath, CloseTrack, ReparentObjective, GiveModeName, ClampRuleValue,
                                 GateNetworkNode, MakeTintable, LocateSource, OpenGraphNode, SelectAndFrame, OpenPreferences,
                                 UseStockGametype, FillTeamSpawns, SetParentLevel,
                                 // W4 (WAVE4 3.2, S0b): append only, one id per line with its owner packet
                                 FitReflectionProbes,   // W4-ERR-BAKE
                                 // W5 (WAVE5 3.2, S0b on w5-s0): append only, one id per line with its owner packet
                                 AddCanvasReceiver,     // W5-OBJECTS
                                 UseWholeModel,         // W5-OBJECTS
                                 // cdn-integ (merged into W6's base, WAVE6 4.2 R0'): Quest report fixes and the compiler settings link
                                 QuestHide, QuestReplaceModel, QuestKeepRaw, QuestTakeSuggestion, QuestTextureCap,
                                 QuestRemoveOverride, OpenScriptCompilerSettings, QuestKeepAllLights,
                                 // W6 (WAVE6 4.2, S0b): append only, one id per line with its owner packet
                                 LightUseBoth,          // W6-BAKE
                                 EvenScale,             // W6-EXPORT
                                 RestoreScale,          // W6-EXPORT
                                 ActorFreshNodeid,      // W6-BAKE: BAKE.CHART.DUPLICATE_BAKE_ID
                                 LightFreshId,          // W6-BAKE: LIGHT.ID_CLASH
                                 MakePrimarySpawn,      // W6-MODE (W6b train): VAL.SPAWN.PRIMARY, an arena map with no primary
                                 // W7 (WAVE7 5.3 item 7): append only; inert until its owner packet registers a handler
                                 ScriptCreateVariable,    // W7-HEAL
                                 ScriptInsertWait,        // W7-HEAL
                                 ScriptPickActor,         // W7-HEAL
                                 ScriptAttachGraph,       // W7-HEAL
                                 InstallAndroidToolchain, // W7-NDK
                                 ReaimPlatformRows,     // VAL.MOVER.LEFT_BEHIND, Make it move from where it stands
                                 ReaimPlatformRowsGuess,   // VAL.MOVER.LEFT_BEHIND_UNSURE: the same, from a guessed rest row
                                 HelperRemoveWire,        // W7-HELPER H1: SCR.GRAPH.HELPER_PORT_OUTPUT / _INPUT
                                 // FW (FW design 2.0 item 3): append only; inert until its owner packet registers a handler
                                 NeedFix,                 // FW-NEEDS
                                 NeedPick,                // FW-GUIDE
                                 OwnValueDeclare,         // FW-VALUES
                                 OwnCopyConvertedMaterial,   // FW-MATERIALS
                                 RebuildOriginRecords,    // FW-ORIGIN C (FWR-11): PRJ.ORIGINS.REFUSED / PRJ.ORIGINS.DAMAGED
                                 SendEndEvent,            // FW-FIXES (FWR-80): VAL.COMBAT.TRACK_END_NO_EVENT
                                 RepairRulesGap,          // MAP.RULES.*: what the game's rules script would do (rules_gaps.hpp)
                                 ZoneOnObject,            // VAL.ZONE.PLACE_UNSURE
                                 AllZonesOnObjects,       // the same, for every zone that is asked about
                                 FinishForMovers,         // BAKE.MOVERS_DARK: finish the whole lighting, light for moving objects included
                                 LimitRound,              // PRE.COMBAT.NO_LIMIT: limit_clock_round
                                 RemoveOldScripts,        // SCR.OLD.DLL: scripts that came as DLLs leave their objects
};
// "add_spawns", "restore_kit", "add_components", "prop_collision", "reload_texture", "delete_unused_materials", "audio_distance";
// empty for None. Stable: the MCP tool names fixes by it.
std::string_view preflight_fix_id(PreflightFix) noexcept;
// "Fix all safe" applies only these: a fix that deletes something the user made is never safe.
bool fix_is_safe(PreflightFix) noexcept;

struct PreflightFinding {
    Severity                severity{Severity::Blocking};
    std::string             code;
    std::string             message;
    std::string             hint;          // what to do about it
    std::vector<ActorId>    actors;        // selected when the finding is clicked
    PreflightFix            fix{PreflightFix::None};
    std::string             kit;           // RestoreKit
    std::vector<CsNameHash> components;    // AddComponents, added to actors.front()
    u64                     texture{};     // ReloadTexture: the Texture resource's name
    bool                    acknowledge{};   // the Play/Export gate shows it at every start, never remembered
    u32                     part{};          // RemovePart: the ModePart id
    std::string             graph;           // the stored graph the finding is about (GateGraph gates it)
    std::vector<std::string> details;        // extra lines; a retitled finding keeps its producer's message first
    std::string             go_to;           // the panel or field that fixes it by hand (finding_text.hpp); empty = none
    u64                     material{};      // UseTextureAlpha, UseFileValues, MakeMatte: the Material resource's name
    u32                     node{};          // with graph: the node a click selects and frames; 0 = the graph only
    std::string             event;           // SendEvent: the event literal actors.front()'s trigger volume is to send
    std::string             fix_label;       // the fix button's text when it names its subject; empty = the fix's own
    std::vector<u64>        zones;           // VisSwitchToRules: the zones it switches; VisSeeZone / VisResetSees: {from, to} (VisZoneId)
    PreflightFix            alt_fix{PreflightFix::None};   // a second one-click fix offered beside `fix`
    std::string             alt_fix_label;
    std::array<f32, 6>      area{};          // VisAddZone: centre xyz, half xyz
    u64                     event_key{};     // SendEvent: the event's hash; `event` stays empty (row 90)

    friend bool operator==(const PreflightFinding&, const PreflightFinding&) = default;
};

// Blocking findings are the ones Play and Export refuse anyway; the rest may be continued past.
bool blocks(const PreflightFinding&) noexcept;

// The Play/Export gate ("Before you go"). It holds on any acknowledge finding and on fixable warnings, never when a
// finding blocks (the job refuses those itself). pass() is the user's "anyway" click: it lets through exactly the
// start it resumes, so the next start asks again.
class PreflightGate {
public:
    bool holds(std::span<const PreflightFinding>);
    void pass() noexcept { pass_once_ = true; }

private:
    bool pass_once_{};
};
// The findings the gate lists: every acknowledge finding, then up to `others` other non-Info findings.
std::vector<const PreflightFinding*> gate_rows(std::span<const PreflightFinding>, std::size_t others);

// The census requirements an object misses: its kind's name and the addable components it lacks.
struct MissingComponents {
    std::string              kind;
    std::vector<CsNameHash>  systems;
    std::vector<std::string> names;   // parallel to systems
    bool                     networked{};   // one of its kinds keeps itself in step for every player: a Warning
};

// One census kind as the missing-components check reads it.
struct CensusKind {
    CsNameHash               system{};
    std::string              name;        // as the finding names it, lowercase
    std::vector<CsNameHash>  required;    // the addable components its stock objects carry
    std::vector<std::string> names;       // parallel to required
    bool                     networked{};   // a multiplayer requirement: checked on every object that carries it
};
// The first kind in `kinds` the object carries (its own kind) and every later networked one it carries, their missing
// components merged, each once. A later kind that is not networked is skipped: its parts come from objects of that
// kind alone, and placed templates of other kinds would read as broken. nullopt when the object carries no kind.
// O(kinds x components).
std::optional<MissingComponents> missing_by_kinds(const model::Actor&, std::span<const CensusKind> kinds);
// A component type that keeps its object in step for every player: CR15Net* and CR15SyncGrabCR.
bool networked_component_type(std::string_view type_name);

// ER-09: a cancel, an "already there / nothing to do" or a normal game exit. It is reported as a neutral status
// line, never as an error, though the call that returns it still did nothing.
bool not_an_error(std::string_view code) noexcept;

namespace detail {
// P14-2's must-fail arm (preflight_tests): only the first kind the object carries is checked, the old behaviour.
inline bool g_census_first_kind_only = false;
// Must-fail: VAL.MOVABLE.INCOMPLETE offers no Make movable fix, as before AUDITFIX.
inline bool g_mutant_movable_no_fix = false;
inline bool g_every_outcome_an_error = false;   // ER-09's must-fail arm: not_an_error is always false
}  // namespace detail

// For a Quest export that was refused because the script compiler is missing; a PC map needs none. The fix
// (InstallCompiler) looks for the compiler again and, if it is still missing, opens the install for the user to
// approve. The install itself needs that approval, so the fix only asks for it: take_toolchain_install_request.
PreflightFinding install_compiler_finding();
bool has_attached_scripts(const model::Document&, const script::GraphStore*, std::string_view map_name);
// True once after apply_fix ran an InstallCompiler fix: the app then shows the compiler page and the install.
bool take_toolchain_install_request() noexcept;

using MissingComponentsOf = std::function<std::optional<MissingComponents>(const model::Actor&)>;

struct PreflightSources {
    std::span<const model::ValidationIssue> level;     // EditorController::validation().issues()
    std::span<const Diagnostic>             scripts;   // preflight_script_checks
    std::span<const Diagnostic>             mode;      // EditorController::mode_checks()
    std::span<const Issue>                  bake;      // the bake panel's issues
    std::string_view                        map_name;  // the name Play and Export write
    MissingComponentsOf                     missing_components;   // empty: no census yet
    std::function<std::string(const model::Actor&)> label;        // empty: the actor's own name
    std::span<const ScreenScript>           screen_scripts;   // screen_scripts(); the not editable ones become notes
    std::span<const PreflightFinding>       materials;        // material_findings()
    std::span<const PreflightFinding>       script_proof;     // unchecked_findings(preview_unchecked(...))
    const VisShipReport*                    visibility{};     // plan_shipped_pvs(doc); null: validate computes it
    const ProducerContext*                  context{};        // FW: producer_context(c); null: an empty context
};

// The preflight rows for the PVS Play and Export ship (VISZONES 5.12): PRE.VIS.NO_CULLING when all_visible_safe
// ships, else the planner's VIS.* findings. VZ4-checks registers its findings through this too.
void add_visibility_findings(const model::Document&, const VisShipReport&, std::vector<PreflightFinding>& out);

// The document state a vis_check job ran on; its findings join the preflight while the state is unchanged.
struct VisCheckStamp {
    const void* doc{};
    std::size_t publishes{}, side_edits{};
    u64         graphs{};   // GraphStore::revision
    friend bool operator==(const VisCheckStamp&, const VisCheckStamp&) = default;
};
VisCheckStamp vis_check_stamp(const EditorController&);
// Any thread.
void remember_vis_check(VisCheckStamp, std::vector<VisShipFinding> rows);

// TEX.BUDGET's two sides: the stock texture bytes the level loads anyway, and the most any stock level loads.
struct TextureBudget {
    u64 level_stock_bytes{};
    u64 largest_level_bytes{};
};
// Both sums are over each stock load list's textures (its archives' included), derived from the corpus once per
// corpus index. `level`, else `parent`, picks the level's list; neither listed leaves level_stock_bytes 0.
// nullopt without a corpus.
std::optional<TextureBudget> stock_texture_budget(const std::filesystem::path& corpus, std::string_view level,
                                                  std::string_view parent);

struct MaterialPreflightInputs {
    std::span<const MaterialSummary> custom;    // project_materials()
    std::span<const TextureSource>   sources;   // EditorController::texture_sources()
    std::optional<TextureBudget>     budget;    // nullopt: no TEX.BUDGET check
    std::function<bool(u64)>         is_stock_texture;   // a Document texture the corpus already has costs nothing extra
    std::optional<SourceStamp> (*stat)(const std::filesystem::path&) = peek_source;
};
// TEX.FORMAT.UNSUPPORTED, TEX.SOURCE.MISSING / .CHANGED, TEX.BUDGET, MAT.PREVIEW.APPROX and MAT.CUSTOM.UNUSED over the
// Document's textures and the project's custom materials. O(materials + textures); reads each recorded source file.
std::vector<PreflightFinding> material_findings(const model::Document&, const MaterialPreflightInputs&);
// The above over the controller's state and the corpus budget, plus the existing slot gate codes (MAT.SLOT.*) for
// every static prop slot drawing a custom material that its gates no longer accept, and the looks lints
// MAT.LOOK.SHINY_MOVING and MAT.LAYER.UNDRAWN. `unbaked` is the bake status's unbaked_imports.
std::vector<PreflightFinding> material_findings(const EditorController&, std::span<const ActorId> unbaked = {});
struct ProbeLitUse { ResourceId material{}; std::vector<ActorId> actors; };
// The same a few milliseconds a call, for one call a frame: always the same `at` and `out`. True once done.
struct MaterialCheckPlace {
    int                          part{};
    std::size_t                  next{};   // of `custom`
    std::vector<MaterialSummary> custom;
    std::vector<ProbeLitUse>     probe_lit;   // a walk over the map, so read once
};
bool material_findings_step(const EditorController&, std::span<const ActorId> unbaked, MaterialCheckPlace& at, std::vector<PreflightFinding>& out);

// The looks lints (MATERIALS_DESIGN 5.11). The game lights two kinds of import by probes and the sun, never by a
// lightmap: one made movable (imported_movable_model, the export's movable set) and a static one no bake covers
// (unbaked_import_actors). Shiny metal on either mirrors the level's reflection probe.
inline constexpr f32              kShinyMetal = 0.5f;        // effective metal at or above
inline constexpr f32              kShinyRoughness = 0.35f;   // effective roughness at or below
inline constexpr f32              kMatteMetal = 0.f;
inline constexpr f32              kMatteRoughness = 0.6f;
inline constexpr std::string_view kShinyMovingNote = "Shiny metal on a moving object reflects the room like a mirror";
// The materials Document meshes draw on either probe-lit route, ascending, each with the actors drawing it.
std::vector<ProbeLitUse> probe_lit_materials(const model::Document&, std::span<const ActorId> unbaked);
// The metal and roughness the game draws when they make shiny metal; nullopt otherwise. A surface map the editor
// cannot read leaves the sliders as safe bounds: metal adds the map's R, roughness multiplies by its G.
struct ShinyLook { f32 metal{}, roughness{}; };
std::optional<ShinyLook> shiny_metal(const EditorController&, const MaterialGraph&);
// The MakeMatte fix: Metal 0 and Roughness 0.6 on Material resource `material` (its name). ONE undo entry.
Status make_matte(EditorController&, u64 material);
// "<layer>: <socket>" for each value the material stores on a socket its current base cannot draw.
std::vector<std::string> undrawn_values(const MaterialGraph&);

namespace detail {
// P9's must-fail arms (material_preflight_tests): each drops one probe-lit route, or the undrawn lint.
enum class LooksMutant : u8 { None, NoMovableRoute, NoUnbakedRoute, NoUndrawn };
inline LooksMutant g_looks_mutant = LooksMutant::None;
}  // namespace detail
// The ReloadTexture fix: re-imports the recorded source of Texture `texture` through the material that binds it.
Status reload_texture_source(EditorController&, u64 texture);

// The export's own script refusals that need no compile (attached graphs' hosts and variable rows).
std::vector<Diagnostic> preflight_script_checks(const model::Document&, const script::GraphStore*, std::string_view map_name);
// SCR.UNCHECKED_PARTS: one acknowledge Warning per graph with unchecked parts, its message naming every part.
std::vector<PreflightFinding> unchecked_findings(std::span<const UncheckedPart>);
// The unchecked parts Play and Export of `map_name` would ship: the stage's own unchecked_parts over the editor's
// script catalogue and editor_script_proof(). Empty without a catalogue (the export then refuses). `events` is the
// project's kept event names, as the export compiles with them.
std::vector<UncheckedPart> preview_unchecked(const model::Document&, const script::GraphStore*, const script::EventRegistry* events,
                                             std::string_view map_name);
// The proof view every editor export and preview reads; empty (ProofLedger::none()) until S3 P1's ledger loads.
ScriptProof editor_script_proof();
void        set_editor_script_proof(ScriptProof);   // tests: a fixture ledger
// The proof view over `ledger` (script::proof_report's gaps); the ledger must outlive the returned function.
ScriptProof ledger_script_proof(const script::ProofLedger& ledger);

namespace detail {
// S3 P10's must-fail arms (preflight_tests, agent_script_tests).
enum class UncheckedMutant : u8 { None, GateIgnoresAcknowledge, GateRemembersPass, PreviewOmitsProof, DropSaveBound };
inline UncheckedMutant g_unchecked_mutant = UncheckedMutant::None;
// BSMOVER must-fails (agent_content_tests): one VAL.MOVER rule left out.
enum class MoverRuleMutant : u8 { None, UndrivenOff, SnappedOff };
inline MoverRuleMutant g_mover_rule_mutant = MoverRuleMutant::None;
inline bool            g_mutant_no_sender_off = false;   // VAL.EVENT.NO_SENDER never fires
}  // namespace detail

// VAL.SCRIPT.TARGET: an attached graph opens or moves imported models whose walls are part of the level (fixed_walls.hpp),
// one finding per graph; its fix makes all of them movable (ids kept). VAL.SCRIPT.TARGET_GAME: the same for one of the
// game's own static models, which can't be made movable; fix Remove step. VAL.SCRIPT.NO_LIGHT: a step that changes an
// object's own light, which no object has; fix Remove step.
// Also the mover rules (Warning), over the same attached graphs:
// - VAL.MOVER.UNDRIVEN: an object with Animated mover rows that no graph's EnablePlatform node names, so it never
//   moves; fix DriveMover (Drive with events...). A stock-model mover on a level that runs stock scripts is left
//   out: those (the tube doors' e67361bf) name their doors through variables, not literals.
// - VAL.MOVER.SNAPPED: a TransformSetPosition node aimed at an object with mover rows: the snap and the slide fight
//   and the object teleports (it seems to vanish); fix Remove node.
// - VAL.EVENT.NO_SENDER: an OnEvent listening for an event nothing raises (no trigger, button, graph, engine, mode
//   phase or stock script), such as a self-minted relay with no sender. An event a stock script sends or listens for
//   counts as raised, which covers the state entries (main_loop_enter). `project` names the project's minted events.
std::vector<PreflightFinding> script_target_findings(const model::Document&, const script::GraphStore&, std::string_view map_name,
                                                     const script::EventRegistry* project = nullptr);

// VAL.SCRIPT.TARGET_MISSING (Warning): the names `made`'s running scripts look up that `source` has and `made` lacks
// (script_target_misses), one detail line each; the hosts are selected. preflight runs it on a map made from a
// template, against the template's source. `cache` must belong to `source`.
struct ScriptTargetCache;
std::vector<PreflightFinding> script_target_miss_findings(const std::filesystem::path& corpus, const model::Document& source,
                                                          const model::Document& made, ScriptTargetCache& cache);

// An imported mesh placed as a Static model: the objects EditorController::make_movable converts.
bool imported_static_model(const model::Document&, const model::Actor&);
// The imported mesh a moving model (CInstanceModelCR) draws, if it draws one: the objects make_movable repairs.
std::optional<u64> imported_movable_model(const model::Document&, const model::Actor&);

// Blocking first, then warnings, then notes; within a severity in source order. Pure over its inputs:
// the callers cache it and run it on demand, never per frame.
std::vector<PreflightFinding> validate(const model::Document&, PreflightIntent, const PreflightSources&);

// validate() over the sources Play and Export use: the controller's level validator and mode checks, and the
// attached graphs' script checks. `bake` (the bake status's issues) and `missing_components` (the stock census)
// are the caller's; empty when it has none. The Validation panel, the gate and the MCP tool all call this.
// Without `wait_for_visibility` the VIS.* findings are those of the last finished plan; the ones for this edit join once
// shipped_pvs_generation() or open_pairs_generation() (vis_rooms.hpp) has moved.
std::vector<PreflightFinding> preflight(const EditorController&, const script::GraphStore*, PreflightIntent,
                                        std::string_view map_name, std::span<const Issue> bake,
                                        MissingComponentsOf missing_components, std::span<const ActorId> unbaked_imports = {},
                                        bool wait_for_visibility = true);
u64 shipped_pvs_generation() noexcept;
bool shipped_pvs_known(const EditorController&);   // false until the open map's first plan is finished

// preflight() in parts of a few milliseconds, for the window: one step() a frame. Every step reads the controller and the
// graphs again, so the caller drops the run as soon as either has changed.
class PreflightRun {
public:
    PreflightRun(const EditorController&, const script::GraphStore*, PreflightIntent, std::string map_name, std::vector<Issue> bake,
                 MissingComponentsOf missing_components, std::vector<ActorId> unbaked_imports, bool wait_for_visibility);
    ~PreflightRun();
    PreflightRun(PreflightRun&&) noexcept;
    PreflightRun& operator=(PreflightRun&&) noexcept;

    bool                          step();   // true once the findings are complete
    std::vector<PreflightFinding> take();

private:
    struct State;
    std::unique_ptr<State> state_;
};

// The finding's fix as one undoable edit. `near` places restored or added objects when nothing else
// does. Refused with a plain sentence when the finding has no fix.
Status apply_fix(EditorController&, const PreflightFinding&, Vec3 near);
// The finding with its alt_fix as its fix, for the second button and the agent's validate.fix {fix}.
PreflightFinding as_alt_fix(const PreflightFinding&);

}  // namespace echo::ui
