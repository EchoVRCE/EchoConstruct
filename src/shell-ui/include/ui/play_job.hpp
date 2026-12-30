#pragma once

// Export and Build & Play as one job the editor polls once a frame. The export runs on a worker
// thread from a snapshot of the session, so the editor stays live and Cancel works; Play then checks
// the install, installs the same file into the maps folder, launches the game offline on it and
// follows it through PlayMonitor (logs, markers, network guard) until the game closes.
//
// Threads: the constructor, poll(), cancel() and the destructor belong to the UI thread. The worker
// never touches the controller or the live session; everything it produces waits in the job until
// poll() hands it over.

#include <atomic>
#include <chrono>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <echo/distribution/game_maps.hpp>
#include <echo/distribution/play.hpp>
#include <echo/evr/evr_runtime.hpp>
#include <echo/nevr/local_maps.hpp>
#include <ui/controller.hpp>
#include <ui/level_layers.hpp>
#include <ui/map_builder.hpp>
#include <ui/publish_cdn.hpp>

namespace echo::quest { class ConversionReport; class QuestEncodeCache; struct MapRow; }
#include <ui/play_start.hpp>
#include <ui/server_file_job.hpp>

namespace echo::ui {

// Everything a map brings that its package doesn't hold: own screens, scripts' rows, sounds, rules files. Quest gets all of it.
std::vector<quest::MapRow> rows_beside_package(const BuiltMap& built);

// ── The game install ─────────────────────────────────────────────────────────────────────────────

// Finding Echo VR, in this order: the folder saved in Settings, the Oculus libraries the Oculus app
// registered, the default Oculus folders, and last the user's own pick (accept_picked_game_folder).
enum class GameSource : u8 { Saved, OculusLibrary, DefaultFolder, NotFound };

struct GameSearchPlaces {
    std::filesystem::path              saved;              // empty when nothing is saved
    std::vector<std::filesystem::path> oculus_libraries;   // library roots, each holding Software\ready-at-dawn-echo-arena
    std::vector<std::filesystem::path> default_libraries;
};

struct GameDiscovery {
    std::optional<std::filesystem::path> folder;
    GameSource                           source{GameSource::NotFound};
    std::vector<std::string>             steps;   // one plain sentence per place looked, in order
};

// `registry_hive` empty reads the user's registry; tests pass a private hive file whose root holds a
// `Libraries` key shaped like the Oculus app's.
std::vector<std::filesystem::path> oculus_library_roots(const std::filesystem::path& registry_hive = {});
std::vector<std::filesystem::path> default_oculus_libraries();   // %ProgramFiles%\Oculus\Software and the x86 one
GameSearchPlaces                   game_search_places(const std::filesystem::path& saved);
GameDiscovery                      discover_game(const GameSearchPlaces&);
std::optional<std::filesystem::path> detect_game_install();   // discovery without a saved folder

// The folder the user picked, when it holds bin\win10\echovr.exe. A pick one level off is forgiven:
// the library root, its Software folder, or bin\win10 itself resolve to the game folder.
Result<std::filesystem::path> accept_picked_game_folder(const std::filesystem::path& picked);
// The Settings "Echo VR folder" row, typed or browsed: empty means automatic and is always accepted;
// anything else goes through accept_picked_game_folder, the first-run picker's own check.
Result<std::filesystem::path> accept_game_folder_setting(const std::filesystem::path& entered);

enum class InstallPart : u8 { Game, Runtime };

struct PartCheck {
    InstallPart           part{};
    std::string           name;      // what the player calls it
    std::filesystem::path file;      // where it must be
    bool                  ok{};
    std::string           problem;   // one plain sentence when not ok: what is wrong and what to do
    std::string           own_build;   // set: only the user's yes to this evr::Installed::own_build is missing
};

// What Play needs: echovr.exe, and a complete EVR-Runtime without nEVR beside it. Tests replace `runtime_parts`.
std::vector<PartCheck> check_install(const std::filesystem::path& install_root, const evr::Seams& runtime_parts = {});

// What this game's EVR-Runtime lacks to play a map; nullopt when nothing. Known before any lighting or build.
struct RuntimeNeed {
    std::string text;
    std::string own_build;       // set: only the user's yes to this evr::Installed::own_build is missing
    bool        can_install{};   // Install or Repair in Settings > Game helps
};
std::optional<RuntimeNeed> runtime_need(const evr::Installed&, bool older_loader, bool scripts);
// Nullopt too without a game there: that is Play's own check.
std::optional<RuntimeNeed> runtime_need(const std::filesystem::path& install_root, bool scripts, const evr::Seams& runtime_parts = {});

// Play asks "launch anyway?" before an echovr.exe that differs at a site the map loader needs
// (dist::check_game_version), naming each one, unless the player turned the check off in Settings.
// Empty: no question. A missing or unreadable exe is not asked about: preflight refuses it.
std::vector<std::string> game_version_question(const std::filesystem::path& install_root, bool version_check_on);

// Installing nevr and the plugin, behind the consent dialog: app/nevr_ui.cpp (echo::nevr::run_install).

// ── The job ──────────────────────────────────────────────────────────────────────────────────────

enum class JobKind : u8 { Export, Play };

enum class JobStage : u8 { Exporting, Installing, Launching, Loading, InGame, Finished, Failed, Cancelled,
                            BakingPreview, BakingFinal };

std::string_view stage_name(JobStage);

struct JobRequest {
    JobKind                               kind{JobKind::Play};
    ExportOptions                         export_options;   // Play with no output: a file in the build folder
    std::string                           author;
    std::string                           made_with;   // the editor and its version, written into the PC map files
    std::string                           project;     // Export: map_identity, so the game keeps a backup of the user's other maps
    std::filesystem::path                 install_root;
    std::filesystem::path                 maps_root;        // empty = maps_folder(install_root); set = ECHOMAPS_ROOT (runner, tests)
    std::string                           gametype{"Social_2.0"};
    dist::PreflightOptions                preflight;
    std::chrono::steady_clock::time_point clicked{std::chrono::steady_clock::now()};
    ScriptProvider                        scripts;          // the level's graphs, snapshotted at the click
    bool                                  bake_before_play{true};   // off: Play ships stale lighting unbaked (bake_for_ship)
    bool                                  allow_unfinished{};   // the caller lists what is unfinished; an online publish still refuses it
    bool                                  allow_unbaked_movables{};   // on (experimental): with bake_before_play off, unbaked imports ship as movables instead of baking
    bool                                  full_rebake_on_export{};   // Export lights every surface again, not only the out-of-date ones
    // Off: a bake that cannot run (no ray-tracing GPU, a driver failure, a failed bake) stops the job instead of
    // shipping fallback lighting (fallback_lighting_for_ship). The must-fail lever of the fallback rows.
    bool                                  lighting_fallback{true};
    bool                                  stage_only{};   // Play: export and install, then stop before starting the game
    bool                                  copy_into_game{true};   // Export: off writes the output folder only, never the maps folder
    bool                                  replace_running_game{true};   // Play while the last Play's game runs: close it first (off: PLAY.RUNNING)
    std::vector<std::string>              launch_args;    // the player's own, appended after the editor's (dist::parse_launch_arguments)
    // Set: the map is one level of a custom host family. Its copies of the host and the host's other sub-levels
    // are written beside it and installed with it, and Play starts the host copy.
    std::optional<HostCopyPlan>           host_copy;
    evr::Seams                            runtime_parts;       // tests replace parts of the runtime's checks
    std::filesystem::path                 test_start_dll;      // empty = EchoConstructTestStart.dll beside the editor
    std::chrono::milliseconds             sign_in_wait{30'000};   // after a refused sign-in the test is closed
    std::chrono::milliseconds             quiet_wait{120'000};    // without any sign from the game the player is told once
    // Quest export (QUEST_EXPORT_DESIGN §5.1, §5.5): copied from the project at the click; the agent may pass its own.
    persist::ExportTargets                targets;
    std::filesystem::path                 quest_data;               // empty: the Quest target reports it and PC still writes
    std::optional<std::string>            quest_replace_level;      // the stock Quest level the pack replaces
    bool                                  quest_level_by_mode{};   // choose_headset_level picked it: nobody was asked
    bool                                  quest_headset_test_pack{};   // also write content-<id>.zip: every export for Quest does
    bool                                  quest_replace_acknowledged{};   // the Replace / Cancel answer
    persist::QuestRuntime                 quest_runtime = persist::QuestRuntime::Stock;   // QuestExportSettings::runtime
    // Set: Export is "Publish to CDN" (CDN E3). After the .kfclvl, the job writes the PC (and Quest) packages and
    // publishes them to the channel (run_cdn_publish); request.run records every step, upload and finding.
    std::optional<CdnPublishRequest>      cdn_publish;
    PlayStart                             start;   // Play: where the player starts; only the job's copy of the level moves
    // Play again: the files the last Play installed, its inputs unchanged. Set: no bake and no export, the job installs
    // and starts these.
    std::vector<std::filesystem::path>    reuse_package;
    std::vector<Issue>                    start_notes;   // start_play_job: what applying `start` said; the job reports them
};

// The only setter of the project-derived target fields: targets, quest_data, the headset test pack and the level it
// replaces, the acknowledgement, quest_runtime, and with a host copy suffix host_copy and the level renames.
Status apply_project_export_settings(JobRequest&, const persist::ProjectSettings&, std::string_view map,
                                     const std::filesystem::path& quest_data);

// The level a Quest export emits: only the main map may take the headset pack's replace level.
enum class QuestLevelRole : u8 { Main, FamilyCopy };
std::string quest_level_name(const JobRequest&, QuestLevelRole, const std::string& level);

// The derived-data cache every editor process shares, so only the first Quest export of a Quest data folder is cold.
std::filesystem::path quest_export_cache_dir();

// Where Export puts a map: "<map> for PC\<map>.kfclvl" in the map's own folder, and beside that "<map> for Quest" with the
// map file for the headset, its report and ledger, and the test pack when it is on.
std::filesystem::path pc_export_file(const std::filesystem::path& map_folder, const std::string& map_name);
std::filesystem::path quest_export_folder(const std::filesystem::path& pc_folder, const std::string& map_name);

// What tells the open map apart from others of its name: its file, or unsaved_identity while it has none.
std::string map_identity(const EditorSession&);
std::string unsaved_identity(const EditorSession&);

// What a stage-only Play would have started: the game exe, its exact arguments, the variables it
// adds to the environment, and the installed map it would load.
struct StagedLaunch {
    std::filesystem::path                              exe;
    std::wstring                                       arguments;
    std::vector<std::pair<std::wstring, std::wstring>> environment;
    std::filesystem::path                              installed;
};

// "ECHOMAPS_ROOT=<dir> "<exe>" <arguments>", as one line a person or agent can read or rerun.
std::string staged_command_line(const StagedLaunch&);

enum class LineLevel : u8 { Info, Success, Warning, Error };

struct JobLine {
    LineLevel        level{LineLevel::Info};
    std::string_view source;   // "editor", "loader", "game" or "guard"
    std::string      text;
};

// The source of a game log line in the script trace (dist::script_trace_kind).
inline constexpr std::string_view kScriptTraceSource = "script";

// The lines one watched log event gives the Play panel: the log line itself when it is shareable (a script
// line under kScriptTraceSource, an error as a warning), then its marker's sentence.
void append_event_lines(std::vector<JobLine>&, const dist::PlayEvent&);

// One export target's outcome. NotAsked: the request did not ask for it.
enum class TargetStatus : u8 { NotAsked, Running, Written, Failed, Cancelled };
struct TargetResult {
    TargetStatus          status{TargetStatus::NotAsked};
    std::filesystem::path path;   // the .kfclvl, or <map>_lowspec.quest.kfclvl for Quest; empty unless Written
    std::filesystem::path pack;   // Quest: content-<id>.zip; empty unless it was written and passed its check
    std::string pack_replaces;    // Quest: the level the map takes the place of on the headset; empty: it is its own level
    u32 converted{}, dropped{}, unverified{}, overrides{};   // Quest: the report's entries by step; PC: zero
    std::string why;   // Quest, when it is not Written: the first reason
};

// One warning line per PC texture the Quest half could not convert, naming it: the Quest default stands in, never silently.
std::vector<std::string> quest_unconverted_texture_lines(const quest::ConversionReport&);
// The persistent encoded-texture cache every Quest export of this process uses.
quest::QuestEncodeCache& quest_texture_cache();

struct JobUpdate {
    std::vector<JobLine> lines;
    std::vector<Issue>   issues;
    std::shared_ptr<quest::ConversionReport>       quest_report;   // null until the Quest target ran; poll fills its names
    TargetResult         pc, quest;
    std::shared_ptr<ServerFileJob> server;   // an Export's file for game servers, from when it is begun: the export waits for it
};

// Milliseconds from the click; nothing until that step finished.
struct JobTimings {
    std::optional<double> exported;
    std::optional<double> installed;
    std::optional<double> launched;   // B8: the game process started
    std::optional<double> map_loaded;
    std::optional<double> in_game;
};

class PlayJob;

// ── The test loop: what changed since the last Play, and Play again (TL-01, TL-03) ──────────────

// A project file the job reads while it runs, as it was when stamped.
struct FileStamp {
    std::filesystem::path           file;
    std::uintmax_t                  bytes{};
    std::filesystem::file_time_type written{};
    bool operator==(const FileStamp&) const = default;
};
FileStamp              stamp_of(const std::filesystem::path&);
std::vector<FileStamp> stamp_sounds(const CustomSoundSet&);

// Everything a Play's or Export's package depends on. Two equal inputs ship the same map, and a publish question stands
// for these: what snapshot_for_export or a JobRequest gains needs a field here or in play_request_key.
struct PlayInputs {
    u64                             generation{};          // the open map (EditorSession::generation)
    u64                             edit_revision{};
    u64                             label_revision{};
    u64                             graphs_revision{};
    u64                             file_edits_revision{};
    u64                             publish_generation{};
    u64                             side_edits{};         // rules and the game mode
    u64                             project_revision{};
    u64                             layer_edits{};        // bake_layer_edits
    bakes::FinalQualitySetting      bake_quality;
    std::vector<FileStamp>          sounds;
    std::vector<std::string>        done_steps;   // the history's done labels: rule edits bump no document revision
    std::string                     request;      // play_request_key of the request
    std::filesystem::path           corpus;
    std::filesystem::file_time_type corpus_written{};   // the game data: re-extracting it rewrites the folder
    bool operator==(const PlayInputs&) const = default;
};

// The request fields the package and the launch depend on, as one comparable string.
std::string play_request_key(const JobRequest&);
// The inputs of a Play of the open map with `request`, read from the controller (no hashing, no file reads but a stat of the
// game data and of each own sound).
PlayInputs  play_inputs(EditorController&, const JobRequest&);
// Main thread: a number for `now`, the same as the last call's while the inputs are equal and never used again after.
u64         inputs_mark(PlayInputs now);

// Recorded on each Play that reached the game; a failed or cancelled Play never moves it.
struct PlayMark {
    PlayInputs                             inputs;
    std::size_t                            journal_position{};   // done history steps at the launch
    u64                                    document_revision{};  // edit_revision at the launch
    std::chrono::system_clock::time_point  time{};
    std::shared_ptr<const model::Document> document;   // the level as the user had it (before any Play start)
    std::vector<std::filesystem::path>     package;    // the files that Play installed
};

// The package Play again installs: the mark's, when `now` equals its inputs and every file is still on disk.
std::optional<std::vector<std::filesystem::path>> play_again_package(const PlayMark*, const PlayInputs& now);

enum class ObjectChangeKind : u8 { Added, Removed, Moved, Changed };
struct ObjectChange {
    ActorId          actor{};   // Removed: the id it had at the mark, which no longer selects
    ObjectChangeKind kind{};
    std::string      label;     // the ObjectRef label
    bool             goal{};
    bool             spawn{};
};
struct PlayChanges {
    bool                      nothing_to_compare{};   // no Play yet
    bool                      same{};                 // nothing changed since the mark
    std::vector<std::string>  edits;    // history steps done since the mark, oldest first
    std::vector<std::string>  undone;   // steps the mark had that are undone now ("undone since the last Play")
    std::vector<ObjectChange> objects;  // by level order
    std::vector<std::string>  what_to_check;   // short lines derived from the change kinds
};
// Built when the panel opens or a revision changes, never per frame: O(actors) plus the history labels.
PlayChanges play_changes(const PlayMark*, const model::Document& now, const PlayInputs& now_inputs, const NameTable& names);

// Must-fails of play_loop_tests: AlwaysReuse reuses the package whatever changed; StartWritesDoc moves the open
// level's spawns instead of the job's copy.
enum class PlayLoopMutant : u8 { None, AlwaysReuse, StartWritesDoc };
void set_play_loop_mutant(PlayLoopMutant);

// The snapshot a Play or Export ships: the open level, with `request.start` applied to this copy only.
ExportSnapshot play_snapshot(EditorController&, const JobRequest&, PlayStartResult& start);

// The carried files an export of `snapshot` ships out of date, given the bake parts it rebuilds: the
// same warning the Issues panel shows (VAL.CARRIED.STALE), for the export's result lines.
std::optional<model::ValidationIssue> export_stale_issue(const ExportSnapshot&, bakes::BakeParts rebuilt);
class BakeController;

// The one way Play and Export start: while validation lists an error it returns no job and `refused`
// holds the Issues panel's sentences, the same ones Export repeats.
std::unique_ptr<PlayJob> start_play_job(EditorController&, JobRequest, std::shared_ptr<PlayMonitor>, Status& refused);
// The same, taking the bound bake, the stock set and the cache from `bake` (BAKE design 4.7).
std::unique_ptr<PlayJob> start_play_job(EditorController&, JobRequest, std::shared_ptr<PlayMonitor>, Status& refused,
                                        const BakeController& bake);

class BakePipeline;

class PlayJob {
public:
    // Without a BakeController there is no bake cache, so this job bakes no part: a stock-derived map
    // ships its level's lighting, and a blank map (which has none) is refused BAKE.FAILED.
    PlayJob(ExportSnapshot, JobRequest, std::shared_ptr<PlayMonitor>);
    // Before exporting, the job makes every non-stock part in `parts` current through ensure_bake:
    // Play at Preview (JobStage::BakingPreview), Export at Final (BakingFinal). A failed bake refuses
    // the job with its sentence (BAKE.FAILED, BAKE.NO_DXR) and nothing is written. A Play with
    // bake_before_play off ships stale lighting unbaked, except a blank map's (bake_for_ship), and says
    // which lighting through lighting_note(). The bake waits for any bake already running in this process,
    // then holds the GPU as the editor's own bakes do (gpusafe::HeavyGpuJob, exclusive) until it ends, taken
    // only once something is really baked (GpuLockedPipeline): a current bake never waits for the GPU. Play
    // installs and starts the game only once no bake of this process runs and no parked GPU work is in flight.
    PlayJob(ExportSnapshot, JobRequest, std::shared_ptr<PlayMonitor>, std::shared_ptr<BakePipeline>, bakes::BakeParts parts);
    ~PlayJob();   // cancels and waits for the worker; a game already running is left to the monitor
    PlayJob(const PlayJob&) = delete;
    PlayJob& operator=(const PlayJob&) = delete;

    JobUpdate poll();
    // Before the game starts: stop after the current step. After: close the game.
    void      cancel();
    // For an editor that closes: stops the job or its game, waits until it has gone and takes the test out of the game.
    // False when the game doesn't close or something couldn't be taken out yet; that takes up to 20 seconds.
    bool      close();
    // While a Play whose bake is optional (Bake before Play on) waits for the GPU: ship without baking, as with
    // Bake before Play off. A bake the map needs anyway (a blank map, unbaked imports) still waits.
    void      play_without_bake();
    bool      can_play_without_bake() const;
    // Who holds the machine-wide GPU lock while this job waits for it ("an EchoConstruct test run (x)"); else empty.
    std::string gpu_wait() const;
    // What an Export makes now ("Making the other rooms, 2 of 4"), and how much of that is done, 0 to 1; below 0: not known.
    struct Step {
        std::string text;
        float       share{-1.f};
    };
    Step step() const;

    JobKind                      kind() const noexcept { return kind_; }
    JobStage                     stage() const;
    bool                         done() const;
    bool                         cancelling() const noexcept { return cancel_.load(); }
    JobTimings                   timings() const;
    const std::string&           map_name() const noexcept { return map_name_; }
    std::optional<std::filesystem::path> output() const;   // the written .kfclvl
    std::optional<StagedLaunch>          staged() const;   // set when a stage-only Play finished
    std::string                  lighting_note() const;    // what lighting a Play without a bake ships; empty otherwise
    // BAKE.FALLBACK's sentence when no bake could run and the job shipped fallback lighting instead; else empty.
    std::string                  lighting_fallback() const;
    std::vector<UncheckedPart>   unchecked() const;        // the shipped scripts' unchecked parts, once exported
    std::vector<std::filesystem::path> package() const;    // the files written (Export) or installed (Play), once known
    bool                         reused_package() const noexcept { return reused_; }
    // The game's r14 log once the game has written it; looked for at most every two seconds.
    std::optional<std::filesystem::path> game_log() const;
    // After an Export: where the map is in the game and where the file it replaced went; empty when it wasn't copied.
    std::string                  game_note() const;
    bool                         kept_out_of_game() const noexcept { return kept_out_of_game_.load(); }   // written, but not copied: game_note() says why and what to do
    bool                         can_put_old_map_back() const;
    void                         put_old_map_back();       // game_note() then says how it went

private:
    void set_game_note(std::string text, std::vector<dist::MapBackup> backups = {});
    void keep_out_of_game(std::string why, std::vector<dist::MapBackup> backups = {});
    std::string                            game_note_;     // guarded by mutex_
    std::atomic<bool>                      kept_out_of_game_{};
    std::vector<dist::MapBackup>           map_backups_;   // guarded by mutex_

    Result<std::filesystem::path> stage_local(const JobRequest&, const std::filesystem::path& package);
    // Takes the test map, our plugin and the runtime's setting out of the game again, and says what it did. False when
    // something stays; the next call tries again.
    bool end_test(std::vector<JobLine>& lines);
    void run(ExportSnapshot snapshot, JobRequest request);
    std::optional<BakeStageInput> bake(ExportSnapshot& snapshot);
    std::optional<BakeStageInput> ship_fallback_lighting(ExportSnapshot& snapshot, std::vector<Diagnostic> why);
    void emit(LineLevel, std::string_view source, std::string text);
    // `made_from`: where the object a refused model belongs to is looked up, so the refusal can lead there.
    void fail(std::string_view doing, const std::vector<Diagnostic>&, const model::Document* made_from = nullptr);
    // Export's last step: copies the written files into the maps folder (dist::maps_folder).
    void install_export(const JobRequest&, std::span<const std::filesystem::path> files);
    void set_stage(JobStage);
    void set_step(std::string text);
    double since_click() const;
    void follow_game(JobUpdate&);
    void launch(const JobRequest&, const std::vector<std::filesystem::path>& family_files, bool replaces_stock);
    void finish_staged(const dist::LaunchRequest&, const std::filesystem::path& map);
    void check_waiting(JobUpdate&);   // a sign-in that was refused, or a game that shows no sign of life

    const JobKind                          kind_;
    const std::string                      map_name_;
    const std::chrono::steady_clock::time_point clicked_;
    std::shared_ptr<PlayMonitor>           monitor_;
    std::atomic<bool>                      cancel_{false};
    std::atomic<bool>                      without_bake_{false};
    std::atomic<bool>                      stop_gpu_wait_{false};   // cancel_ or without_bake_: ends a GPU lock wait

    mutable std::mutex                     mutex_;
    JobStage                               stage_{JobStage::Exporting};
    JobUpdate                              pending_;
    JobTimings                             timings_;
    std::optional<std::filesystem::path>   output_;
    std::optional<StagedLaunch>            staged_;
    std::vector<UncheckedPart>             unchecked_;
    std::optional<dist::PlayWatch>         handoff_;
    bool                                   net_stopped_{};
    std::shared_ptr<BakePipeline>          pipeline_;
    bakes::BakeParts                       parts_;
    const bool                             bake_before_play_;
    const bool                             allow_unbaked_movables_;
    const bool                             full_rebake_on_export_;
    std::shared_ptr<CdnRun>                cdn_publish_run_;   // Export with cdn_publish: finished on every failure
    const std::vector<FileStamp>           cdn_sounds_;        // the own sounds of a publish, as they were at the click
    std::filesystem::path                  maps_dir_;
    evr::Seams                             runtime_parts_;
    bool                                   test_in_game_{};         // guarded by mutex_: end_test has something to take out
    std::vector<std::string>               test_files_;             // guarded by mutex_: the test's maps, by their names in the game
    bool                                   ended_early_{};          // guarded by mutex_: a sign that ends the test was seen
    bool                                   told_quiet_{};
    std::chrono::milliseconds              sign_in_wait_{}, quiet_wait_{};
    std::optional<std::chrono::steady_clock::time_point> sign_in_refused_;   // guarded by mutex_
    std::chrono::steady_clock::time_point  last_sign_of_life_{};             // guarded by mutex_
    std::string                            lighting_note_;
    const bool                             lighting_fallback_;
    std::string                            fallback_text_;          // guarded by mutex_
    std::string                            gpu_wait_;               // guarded by mutex_
    bool                                   bake_optional_{};        // guarded by mutex_: the waiting bake may be skipped

    bool                                   reused_{};
    std::vector<std::filesystem::path>     package_;                // guarded by mutex_
    std::filesystem::path                  install_root_;
    u32                                    game_pid_{};             // guarded by mutex_; 0 before the game starts
    std::string                            step_;                   // guarded by mutex_
    std::shared_ptr<ServerFileJob>         server_;                 // guarded by mutex_; what the export waits for
    mutable std::optional<std::filesystem::path> game_log_;         // guarded by mutex_
    mutable std::chrono::steady_clock::time_point game_log_looked_{};   // guarded by mutex_

    std::thread                            worker_;
};

}  // namespace echo::ui
