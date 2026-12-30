#pragma once
// MCP A6: the content domains (catalog, models, gamemode, screens, validation, materials) and the agent jobs
// (export to the project, bakes, model import, the installs the user approved). Everything goes through the editor's
// own APIs. The services that need the app's Shell (the stock census, the starter graphs, the attached graphs, the
// game folder) are installed by the app; a headless rig installs its own. Unset, the read or op says so.
#include <echo/assembler/script_stage.hpp>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <echo/mcp/ec_tools.hpp>
#include <echo/mcp/json.hpp>
#include <echo/scripting/graph_starters.hpp>
#include <ui/gamemode_view.hpp>
#include <ui/play_job.hpp>
#include <ui/preflight.hpp>

#include "approval.hpp"
#include "bridge.hpp"

namespace echo::ui::gamemode {
struct Preset;
}

namespace echo::importers {
class EffectCatalog;
struct PaletteEntry;
struct StockEffect;
}  // namespace echo::importers

namespace echo::shell {
class UserIntent;
}

namespace echo::agent {

// The latest Solve lighting (slow) as the agent's lighting_fit job reads it; `serial` moves on every start.
struct LightingFitOutcome {
    enum class State : u8 { None, Running, Applied, Cancelled, Failed, Declined };
    State       state{State::None};
    std::string message;
    u64         serial = 0;
};

using mcp::Json;

struct KindRow {
    std::string              name, description;
    std::vector<std::string> required;   // component names
};

// The Content panel's Props palette: every stock level's props, as its grid lists them.
struct PropPalette {
    enum class State : u8 { Loading, Ready, Failed };
    State                                     state{State::Loading};
    const std::vector<importers::PaletteEntry>* entries{};   // Ready: the panel's own list; its index is the PaletteEntryId
    std::string                               why;           // Failed: what the panel says
};

// What File > Open, File > New or Recovery's open of an autosave did for an approved open_project / new_project request.
enum class ProjectStep : u8 { Done, Cancelled };

struct ContentServices {
    std::function<std::optional<std::vector<KindRow>>()> kinds;   // nullopt while the stock census is still being read
    std::function<const script::StarterLibrary*()>       starters;
    std::function<std::filesystem::path()>               patterns_folder;   // My patterns; unset: graph.save_pattern is refused
    std::function<void()>                                patterns_saved;    // reads My patterns again into `starters`
    std::function<const script::GraphStore*()>           graphs;
    ui::MissingComponentsOf                              missing_components;
    std::function<std::vector<ui::Issue>()>              bake_issues;
    std::function<std::vector<ActorId>()>                unbaked_imports;   // the bake status's; empty: none
    std::function<std::filesystem::path()>               project_folder;   // Export to the project writes only here
    std::function<std::filesystem::path()>               install_root;     // the game folder; the export reads its stock index
    std::function<std::filesystem::path()>               maps_root;        // empty: the install's maps folder (tests: scratch)
    std::function<ui::GameDiscovery()>                   game_discovery;   // how the game folder was found (Settings or automatically)
    std::function<std::filesystem::path()>               quest_data;       // the Quest data folder the GUI export uses; empty: none chosen
    std::function<Status(bool final_quality)>            request_bake;
    std::function<Status(std::string_view only)>         request_rebake;   // the Bake menu's "selected" | "new" | "out_of_date" only
    std::function<bool()>                                bake_running;
    std::function<f32()>                                 bake_progress;   // 0-1 while a bake runs
    // The job strip's Cancel bake / probe fit / lighting fit, whoever started the job: false when none was running.
    std::function<bool()>                                cancel_bake;
    std::function<bool()>                                cancel_probe_fit;
    std::function<bool()>                                cancel_lighting_fit;
    std::function<std::string(const shell::UserIntent&)> start_lighting_fit;     // "" = started; else the refusal or blocked reason
    std::function<LightingFitOutcome()>                  lighting_fit_outcome;
    // The job strip's Cancel probe check (the coverage check edits start): false when no check was running.
    std::function<bool()>                                cancel_probe_check;
    // Starts a Play or Export job the way the Play panel does (the app passes its bake controller); unset:
    // ui::start_play_job without one.
    std::function<std::unique_ptr<ui::PlayJob>(ui::EditorController&, ui::JobRequest, Status& refused)> start_job;
    // Make scoreboard's stock canvas reads, the canvas card's; unset: mode.scoreboard is unavailable.
    ui::gamemode::TextDonor   text_donor;
    codecs::CanvasBytesLookup stock_canvas_bytes;
    std::function<std::filesystem::path()> corpus_root;   // the game files the editor reads; exports never write there
    std::function<std::filesystem::path()> roster;        // the level roster the stock kiosk and button lists read
    // Main thread. Starts the panel's read when it has not run; unset: create's prop source and catalog props are refused.
    std::function<PropPalette()>           props;
    std::function<std::filesystem::path()> work_dir;      // texture.export and mesh.export's default folder; unset: a temp folder
    // The GUI's own File > Open and File > New (project_menu.cpp), each asking Save / Don't save / Cancel first.
    std::function<Result<ProjectStep>(const std::filesystem::path& project)> open_project;
    std::function<Result<ProjectStep>(std::string_view from, std::string_view name)> new_project;
    // Opens the autosave beside `project` under the map's own path, as Recovery's Open does, after the same unsaved
    // question; the map file is left as it is until the user saves.
    std::function<Result<ProjectStep>(const std::filesystem::path& project)> open_autosave;
    // What a Play or Export has to wait for before start_job may be called ("the map to finish loading"); empty: nothing.
    std::function<std::string()>                                             job_waits_for;
};
void                   set_content_services(ContentServices);
bool                   is_job_kind(std::string_view kind);      // an ec_job start kind
bool                   is_cancel_kind(std::string_view kind);   // a kind ec_job cancel stops whoever started it
const ContentServices& content_services();
// The Props palette once the Content panel has read it; else `who`'s refusal in plain words (E_BUSY while it reads).
Result<const std::vector<importers::PaletteEntry>*> ready_props(std::string_view who);

// ec_job for every kind but the install requests, which tools.cpp gates through the ApprovalQueue.
mcp::ToolResult run_content_job(Bridge&, const mcp::CallContext&, const Json& args);
// An install request the session made, kept so the job can start once the user approves it (any thread).
void remember_install(u32 ticket, InstallRequest);
// The job an approved install started, as "j:<n>" (any thread).
std::optional<std::string> job_of_ticket(u32 ticket);
// ApprovalQueue::on_change (main thread): Approved starts the install's job; anything else forgets the request.
void on_install_decided(Bridge&, u32 ticket, ApprovalState);
std::string_view install_job_kind(InstallKind);   // the ec_job kind an approved request starts
// A Play job's "start": {from: "default"|"camera"|"spawn", spawn?: actor, at?: [x,y,z], yaw?: radians}. Absent is Default.
Result<ui::PlayStart> parse_play_start(const Json& start);
// ec_job start open_project / new_project / save_template, on the main thread: checks the arguments and fills the
// request the card shows. The caller enqueues it.
Result<InstallRequest> project_request(const ui::EditorController&, InstallKind, const Json& args);
inline bool g_mutant_ops6_no_approval   = false;   // open_project opens at once, without the user's Approve
inline bool g_mutant_ops6_play_start_dropped = false;   // a Play request is queued without its args "start"
inline bool g_mutant_ops6_default_play  = false;   // the dispatch sends an open/new request down the Play arm
inline bool g_mutant_ops6_reuse_ticket  = false;   // a busy session gets the awaiting ticket back as its own
inline bool g_mutant_ops6_skip_unsaved  = false;   // the open goes to the controller, past File > Open's unsaved question
inline bool g_mutant_ops6_template_saves_map = false;   // save_template saves the open map to the template (Save As)
inline bool g_mutant_ops6_autosave_opens_map = false;   // open_project from "autosave" opens the damaged map file instead
inline bool g_mutant_ops6_button_field_off = false;      // screen_element shows no When pressed: set_fields cannot reach a button
inline bool g_mutant_ops6_canvas_drops_text = false;     // create's canvas_element source adds a text element without its text
inline bool g_mutant_ops6_probe_check_cancel_off = false;  // ec_job cancel kind probe_check never reaches the job strip's cancel
inline bool g_mutant_ops6_import_auto_off = false;         // import_source's "Always for this model" is accepted and not stored
inline bool g_mutant_ops6_slice_keep_ignored = false;      // face.split's plane keeps the arrow's side whatever `keep` says
inline bool g_mutant_ops6_settings_copy_off = false;       // create's settings_copy source succeeds without copying
void start_waiting_jobs(ui::EditorController&);   // main thread, every frame: starts a play or export once job_waits_for is empty
void clear_content_jobs();   // main thread; a new bridge or a test rig

// The file-path policy for files an agent names (MCP_DESIGN A6): an existing regular file, no "..", no UNC or device
// path, no symlink, and nothing inside the game folder.
Result<std::filesystem::path> checked_input_file(const std::string& path, const std::filesystem::path& install_root);

// S3 P10: the unchecked parts Play or Export of `map` would ship (ui::preview_unchecked over the session's graphs).
std::vector<UncheckedPart> unchecked_for(const ui::EditorController&, const std::string& map);   // main thread
Json unchecked_rows(std::span<const UncheckedPart>);       // [[graph,node,type,why],...]
// ec_job start's `warnings`: [{code:"SCR.UNCHECKED_PARTS",message,unchecked:[...]}], empty when there are none.
Json unchecked_warnings(std::span<const UncheckedPart>);
std::vector<std::string> unchecked_lines(std::span<const UncheckedPart>);   // the approval prompt's list
inline bool g_mutant_mcp_start_no_warning = false;   // ec_job start omits the unchecked warnings

// What Play or Export would list (ui::preflight over the content services' graphs, bake issues and components).
std::vector<ui::PreflightFinding> preflight_findings(const ui::EditorController&, ui::PreflightIntent);
// The Problems list as the panels show it: those findings plus the import, export and bake jobs' reported issues.
std::vector<ui::PreflightFinding> problem_rows(const ui::EditorController&, ui::PreflightIntent);
// A JSON number, bool or string as the literal a mode setting or part arg stores; nullopt for anything else.
std::optional<std::string> json_literal(const Json&);
// F9 G6 (4.9): the gamemode read's mode fields (ops_mode.cpp): summary, win_sentence, status, parts, patterns,
// graph_state, findings, rule fields, presets, screen_kind and screens with their text elements. Main thread.
void add_gamemode_fields(Json& out, const ui::EditorController&);
struct OpContext;
// The Screens page's edit of one canvas element, {text?, colour?: [r,g,b(,a)] sRGB, alpha?}, as one undo step: the
// write of screen.set_field and of the screen_element kind. An alpha or colour leaves the other lanes as they are.
Status write_screen_element(OpContext&, ActorId, u32 row, u64 element, const Json& fields);
// One gamemodes.tsv preset as the gamemode read and the gamemode_presets catalog list it; `family` is the level's.
Json preset_row(const ui::gamemode::Preset&, std::string_view family);
// Must-fail switches for agent_content_tests.
inline bool g_mutant_export_ungated        = false;   // export to the project starts despite Blocking findings
inline bool g_mutant_export_into_game      = false;   // export to the project keeps the job's copy_into_game default
inline bool g_mutant_raw_finding_text      = false;   // a job's log skips the wording table (the producer's line only)
inline bool g_mutant_path_unchecked        = false;   // import takes any path
inline bool g_mutant_catalog_ignores_cursor = false;  // catalog always sends the first page
inline bool g_mutant_setting_unchecked     = false;   // mode.setting skips the setting's range
inline bool g_mutant_fix_applies_nothing   = false;   // validate.fix reports success without applying the fix
inline bool g_mutant_screen_text_uncapped = false;   // screen.set_field writes text past the element's cap
inline bool g_mutant_screens_all_editable  = false;   // the screens read calls every script editable
inline bool g_mutant_bound_by_component_only = false;   // screen_elements' bound_by matches the component, not the element
inline bool g_mutant_material_ref_base     = false;   // a custom material's handle resolves to its stock base
inline bool g_mutant_material_name_raw     = false;   // a game material's name reads the symbol table, not the panel's name
inline bool g_mutant_material_gate_masked  = false;   // material.assign hides the gate's refusal code
inline bool g_mutant_material_dry_run_no_fits = false;   // material.assign omits value.fits
inline bool g_mutant_material_dry_run_lists_refused = false;   // a refused material.assign dry run still lists its targets as changed
inline bool g_mutant_material_ops_skip_api = false;   // material.pass/.rename/.delete answer ok without calling the material API

inline bool g_mutant_mode_part_not_applied = false;   // mode.part.add reports the part without adding it
inline bool g_mutant_mode_fix_builds       = false;   // mode.fix also applies the build/unbuild arms
inline bool g_mutant_mode_create_unapplied = false;   // mode.create reports success without applying the preset
inline bool g_mutant_part_proof_from_template = false;   // mode.part.add/set report the template's proof
inline bool g_mutant_wait_no_progress      = false;   // ec_job wait sends no progress notifications
inline bool g_mutant_wait_hides_log        = false;   // ec_job wait answers without the job's warnings and log
inline bool g_mutant_cancel_agent_jobs_only = false;   // ec_job cancel by kind leaves a GUI-started job running
inline bool g_mutant_mode_fix_per_code     = false;   // mode.fix keys a finding on (code, part), not its graph
inline bool g_mutant_team_cap_16           = false;   // mode.basics takes teams of up to 16 again
inline bool g_mutant_prop_pose_dropped     = false;   // create's prop source places at `at` alone, not in the prop's own turn and size
inline bool g_mutant_props_loading_empty   = false;   // a palette still being read answers as an empty list, not E_BUSY
// The game effect `text` names: a label (case-insensitive) or a stem "0x<hex>". Null when it names none.
const importers::StockEffect* find_effect(const importers::EffectCatalog&, std::string_view text);
// Must-fail switches for agent_parity_tests' particle checks.
inline bool g_mutant_effects_drop_last     = false;   // catalog effects leaves out the last effect
inline bool g_mutant_particle_create_twice = false;   // create particle_effect places the effect twice (one batch step, two objects)
inline bool g_mutant_particle_null_as_zero = false;   // param.<label>: null writes zeros instead of erasing the override
inline bool g_mutant_particle_colour_unchecked = false;   // colour writes where no input reaches the begin colour (white base)
}  // namespace echo::agent
