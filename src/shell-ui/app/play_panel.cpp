#include "play_panel.hpp"

#include <windows.h>
#include <shellapi.h>
#include <commdlg.h>

#include <algorithm>
#include <array>
#include <cstdio>
#include <fstream>
#include <memory>
#include <optional>

#include <echo/foundation/app_data.hpp>
#include <echo/foundation/primitives.hpp>
#include <echo/distribution/exported_files.hpp>
#include <echo/distribution/game_maps.hpp>
#include <echo/distribution/identities.hpp>
#include <echo/distribution/kfclvl_format.hpp>
#include <echo/distribution/stock_index.hpp>
#include <echo/evr/test_start.hpp>
#include <ui/runtime_manager.hpp>
#include <ui/finding_text.hpp>
#include <ui/gamemode_build.hpp>
#include <ui/level_layers.hpp>
#include <ui/object_ref.hpp>
#include <ui/share_info.hpp>
#include <ui/map_cost.hpp>
#include <ui/quest_pc_only.hpp>
#include <ui/quest_script_promote.hpp>
#include <ui/script_export.hpp>
#include <ui/scripts_by_others.hpp>
#include <echo/quest/steps_script.hpp>
#include <echo/scripting/toolchain_install.hpp>
#include "agent/script_graphs.hpp"
#include <ui/publish_info.hpp>

#include "bake_ui.hpp"
#include "commands.hpp"
#include "frame_hooks.hpp"
#include "graph_panel.hpp"
#include <echo/nevr/nevr_local.hpp>
#include "page_work.hpp"
#include "panels.hpp"
#include "play_changes.hpp"
#include "publish_meta.hpp"
#include "ui_kit.hpp"
#include "kit_imgui.hpp"
#include "ui_mode.hpp"
#include "ui_test_hooks.hpp"
#include "validation_panel.hpp"
#include "quest_report_panel.hpp"
#include "selftest_registry.hpp"
#include <echo/quest/quest_content_pack.hpp>
#include <echo/quest/quest_pack_writer.hpp>
#include <ui/quest_report_view.hpp>
#include "versions.hpp"
#include "waiting_job.hpp"
#include "play_export.hpp"
#include "ready_lines.hpp"
#include "runtime_ui.hpp"
#include <ui/shell_layout.hpp>
#include <ui/user_templates.hpp>

namespace echo::shell {
namespace fs = std::filesystem;

namespace {


// A Quest export asked for while the PC was still searched for the script tools, or a Play or Export asked for before an
// opened map was checked: nothing has been chosen yet.
struct WaitingExport {
    std::function<void(Shell&)>           then;
    u64                                   map{};   // the session's generation when it was asked for
    bool                                  first_check{};   // waits for that check, not for the tools
    bool                                  play{};
    std::chrono::steady_clock::time_point since = std::chrono::steady_clock::now();
};

struct PlayUi {
    PlaySettings                      settings;
    bool                              settings_loaded{};
    bool                              cleaned_up{};      // what a crashed editor, or a Play since, left in the game is out
    bool                              clean_up_told{};   // the log says why it isn't
    std::chrono::steady_clock::time_point next_clean_up{};
    std::optional<ui::GameDiscovery>  discovery;
    fs::path                          discovered_for;   // the saved folder `discovery` started from
    std::vector<ui::PartCheck>        checks;
    fs::path                          checked_root;
    bool                              checks_stale{true};
    std::shared_ptr<ui::PlayMonitor>  monitor{std::make_shared<ui::PlayMonitor>()};
    std::unique_ptr<ui::PlayJob>      job;
    std::optional<WaitingExport>      looking_for_tools;
    std::optional<WaitingJob>         waiting;  // started while the lighting fit or a bake ran; starts once they end
    std::optional<WaitingJob>         version_prompt;   // Play is asking whether to launch an untested echovr.exe
    bool                              saw_bake{};   // the job is baking or has baked
    bool                              bake_shipped{};   // the job got past its bake
    std::array<char, kfclvl::kMaxMapNameLength + 1> map_name{};
    // The level, project and Level name the name was chosen for, kept apart so the per-frame compare allocates nothing.
    std::string                       name_for_level;
    std::filesystem::path             name_for_project;
    std::string                       name_for_map;
    std::string                       replace_acknowledged;   // the stock name the R4 checkbox was ticked for
    std::vector<ui::Issue>            reported;   // the Issues the last Play or Export raised
    bool                              show_setup{};   // scroll the panel to Game setup on its next frame
    bool                              bake_again{};   // the export card's Bake again, run by the next tick
    std::optional<dist::MapsScan>     maps_scan;   // read at startup and before every Play
    std::string                       maps_move_result;
    u64                               job_generation{};   // the map the job was started on
    bool                              job_tallied{};
    u64                               tally_generation{~u64{0}};   // the map `tally` counts for
    std::array<JobTally, 2>           tally{};   // by ui::JobKind
    ui::PublishInfo                   publish;   // the open project's Map info (publish.tsv)
    fs::path                          publish_for;   // the map file `publish` was read for
    u64                               publish_seen{~u64{0}};   // ui::publish_generation() when it was read
    bool                              has_thumbnail{};
    std::array<char, dist::kMaxTitleLength + 1>       title{};
    std::array<char, dist::kMaxAuthorLength + 1>      author{};
    std::array<char, dist::kMaxVersionLength + 1>     version{};
    std::array<char, dist::kMaxDescriptionLength + 1> description{};
    std::array<char, 256>                             tags{};
    fs::path                          export_project;   // the project the running Export ships; empty for Play
    std::string                       export_identity;   // its ui::map_identity
    std::optional<ui::PlayMark>       pending_mark;   // the running Play's mark, recorded once it reaches the game
    std::vector<ui::SpawnChoice>      spawns;         // the start chooser's list
    u64                               spawns_revision{~u64{0}};
    u64                               spawns_generation{~u64{0}};
    std::string                       export_version;
    ui::TargetResult                  pc_result, quest_result;   // the job's, as its updates bring them
    std::shared_ptr<ui::ServerFileJob>              server_file;    // the last export's
    std::vector<std::shared_ptr<ui::ServerFileJob>> server_files;   // those whose end the log doesn't have yet
    std::optional<Targets>            export_only;    // the Export window's: the ticked targets that can be made
    bool                              unfinished_listed{};   // the new layout lists what is unfinished, so nothing asks first
    bool                              restart{};           // Play again once the game that was told to close is gone
    bool                              ending_told{};
    std::string                       refusal;        // why the last start was refused
    Targets                           job_targets;
    u64                               job_revision{};
    bool                              lighting_was_open{};   // the job shipped with the lighting unfinished
    bool                              all_read{};     // the job is over and its last update was read

    // The network guard lives in this process: a game left running after the editor closes would be
    // unguarded, so closing the editor closes the game it started.
    ~PlayUi() {
        job.reset();
        if (monitor->running()) monitor->stop();
    }
};

PlayUi& state() {
    static PlayUi ui;
    return ui;
}

fs::path exe_dir() {
    wchar_t path[MAX_PATH];
    const DWORD length = GetModuleFileNameW(nullptr, path, MAX_PATH);
    return fs::path(std::wstring(path, length)).parent_path();
}

fs::path settings_path() { return user_settings_file("echo_editor_play.ini"); }

std::string utf8(const fs::path& path) {
    const std::u8string text = path.u8string();
    return {text.begin(), text.end()};
}

fs::path from_utf8(std::string_view text) { return fs::path(std::u8string(text.begin(), text.end())); }

void load_settings(PlayUi& ui) {
    if (ui.settings_loaded) return;
    ui.settings_loaded = true;
    std::ifstream in(settings_path());
    std::string   line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        const std::size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        const std::string_view key(line.data(), eq);
        const std::string_view value(line.data() + eq + 1, line.size() - eq - 1);
        if (key == "game") ui.settings.game = from_utf8(value);
        if (key == "author") ui.settings.author = value;
        if (key == "export_dir") ui.settings.export_dir = from_utf8(value);
        if (key == "bake_before_play") ui.settings.bake_before_play = value != "0";
        if (key == "allow_unbaked_movables") ui.settings.allow_unbaked_movables = value != "0";
        if (key == "full_rebake_on_export") ui.settings.full_rebake_on_export = value != "0";
        if (key == "check_game_version") ui.settings.check_game_version = value != "0";
        if (key == "own_runtime") ui.settings.own_runtime = value;
        if (key == "launch_args") ui.settings.launch_args = value;
    }
    evr::accept_own_build(ui.settings.own_runtime);
}

bool is_stock_name(Shell& s, std::string_view name) {
    const u64 hash = static_cast<u64>(rad_hash(name));
    return s.session().names().knows(hash) ||
           std::any_of(s.levels.begin(), s.levels.end(), [&](const ui::StockLevelEntry& e) { return e.hash == hash; });
}

void keep_map_name_current(Shell& s, PlayUi& ui) {
    if (!s.session().is_open()) return;
    const std::string& level_name = s.session().map_name();
    const std::string& level = s.session().settings().level_name;
    const std::filesystem::path& project = s.session().project_path();
    if (level == ui.name_for_level && project == ui.name_for_project && level_name == ui.name_for_map) return;
    ui.name_for_level = level;
    ui.name_for_project = project;
    ui.name_for_map = level_name;
    const std::string name = level_name.empty() ? default_map_name(s) : level_name;
    std::snprintf(ui.map_name.data(), ui.map_name.size(), "%s", name.c_str());
}

std::string map_name(const PlayUi& ui) { return ui.map_name.data(); }

// The field edits the Level name itself; emptied, it falls back to the default. An invalid name
// stays in the field (flagged there, refused by Export and Play) and leaves the Level name alone.
void commit_map_name(Shell& s, PlayUi& ui) {
    const std::string typed = map_name(ui);
    const std::string name = kfclvl::to_map_name(typed);
    if (typed.empty() || !name.empty()) {
        const Status renamed = ui::gamemode::rename_map(s.controller, name);
        for (const Diagnostic& d : renamed.diagnostics()) log(s, LogLevel::Warning, d.message);
    }
    if (!name.empty() && name != typed) {
        log(s, LogLevel::Info, "Map names use lowercase letters, digits and _, so '" + typed + "' is saved as '" + name + "'.");
    }
    keep_map_name_current(s, ui);
    // Nothing usable typed, or a fixed name the level already had: show the level's name again.
    if (s.session().is_open() && !kfclvl::is_valid_map_name(map_name(ui))) {
        const std::string& level_name = s.session().map_name();
        const std::string shown = level_name.empty() ? default_map_name(s) : level_name;
        std::snprintf(ui.map_name.data(), ui.map_name.size(), "%s", shown.c_str());
    }
}

// Typing can only make a valid name: capitals become lowercase, a space, '-' or '.' becomes '_', anything
// else is not taken. commit_map_name fixes the one thing left, a name that starts with a digit or '_'.
int map_name_char(ImGuiInputTextCallbackData* data) {
    const ImWchar c = data->EventChar;
    if (c >= 'A' && c <= 'Z') {
        data->EventChar = static_cast<ImWchar>(c - 'A' + 'a');
        return 0;
    }
    if (c == ' ' || c == '-' || c == '.') {
        data->EventChar = '_';
        return 0;
    }
    return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' ? 0 : 1;
}

bool job_running(const PlayUi& ui) { return ui.job && !ui.job->done(); }

LogLevel log_level(ui::LineLevel level) {
    switch (level) {
    case ui::LineLevel::Info: return LogLevel::Info;
    case ui::LineLevel::Success: return LogLevel::Success;
    case ui::LineLevel::Warning: return LogLevel::Warning;
    case ui::LineLevel::Error: return LogLevel::Error;
    }
    return LogLevel::Info;
}

void report(Shell& s, PlayUi& ui, ui::Issue issue) {
    issue.message = ui::name_actors_in(std::move(issue.message), s.session().document(), s.outline);
    ui.reported.push_back(issue);
    s.controller.report_issue(std::move(issue));
}

void start_job(Shell& s, PlayUi& ui, ui::JobKind kind, fs::path output, bool untested_game_accepted = false);

bool editor_bake_running(Shell& s) { return s.bake && s.bake->status().badge == ui::LightingBadge::Baking; }

// The layers load on a worker (Hierarchy); a job started before they land would bake without them.
bool layers_loading(Shell& s) { return s.session().is_open() && s.session().layer_load_in_flight().has_value(); }

// The export compares the map's lighting against the level's original, which a worker reads after the map opens.
bool reading_original_lighting(Shell& s) { return s.bake && s.bake->reading_stock(); }

bool must_wait(Shell& s) {
    return lighting_fit_running() || editor_bake_running(s) || layers_loading(s) || reading_original_lighting(s) || page_work_running(s);
}

const char* waiting_for(Shell& s) {
    if (lighting_fit_running()) return "the lighting fit";
    if (editor_bake_running(s)) return "the lighting being finished";
    if (layers_loading(s)) return "the map to finish loading";
    if (reading_original_lighting(s)) return "the level's original lighting to be read";
    return "an object that is still being read or a picture that is still being painted";
}

void copy_to(std::span<char> buffer, std::string_view text) {
    const std::size_t n = std::min(text.size(), buffer.size() - 1);
    std::copy_n(text.data(), n, buffer.data());
    buffer[n] = '\0';
}

// Read again when another project opens or anything (the agent, a capture, an Export) wrote the info since.
void keep_publish_current(Shell& s, PlayUi& ui) {
    const fs::path project = s.session().project_path();
    if (project == ui.publish_for && ui.publish_seen == ui::publish_generation()) return;
    ui.publish_seen = ui::publish_generation();
    Result<ui::PublishInfo> read = ui::read_publish_info(project);
    if (!read.has_value()) log(s, LogLevel::Warning, read.diagnostics().front().message);
    ui.publish = read.has_value() ? std::move(read.value()) : ui::PublishInfo{};
    // Only what the person typed: the author from Preferences, never an account or folder name.
    if (ui.publish.author.empty()) ui.publish.author = ui.settings.author;
    ui.publish_for = project;
    ui.has_thumbnail = !project_thumbnail_path(project).empty();
    copy_to(ui.title, ui.publish.title);
    copy_to(ui.author, ui.publish.author);
    copy_to(ui.version, ui.publish.version);
    copy_to(ui.description, ui.publish.description);
    copy_to(ui.tags, ui::join_tags(ui.publish.tags));
}

void save_publish(Shell& s, PlayUi& ui) {
    ui.publish.title = ui.title.data();
    ui.publish.author = ui.author.data();
    ui.publish.version = ui.version.data();
    ui.publish.description = ui.description.data();
    ui.publish.tags = ui::parse_tags(ui.tags.data());
    if (Status saved = ui::write_publish_info(ui.publish_for, ui.publish); !saved.ok()) {
        log(s, LogLevel::Warning, saved.diagnostics().front().message);
    }
}

void note_export_shipped(PlayUi& ui) {
    if (ui.export_project.empty()) return;
    Result<ui::PublishInfo> info = ui::read_publish_info(ui.export_project);
    if (!info.has_value()) return;
    info.value().last_exported = ui.export_version;
    (void)ui::write_publish_info(ui.export_project, info.value());
}

// Play counts once the map is in game; Export once the map file is written. Counts belong to the map the job
// started on, so a job that ends after another map opened counts for none.
void tally_job(Shell& s, PlayUi& ui) {
    const ui::PlayJob& job = *ui.job;
    const bool reached = job.kind() == ui::JobKind::Play ? job.timings().in_game.has_value() : job.stage() == ui::JobStage::Finished;
    const bool stopped = job.done() && !reached;
    if (!reached && !stopped) return;
    ui.job_tallied = true;
    if (ui.tally_generation != ui.job_generation) {
        ui.tally = {};
        ui.tally_generation = ui.job_generation;
    }
    JobTally& tally = ui.tally[static_cast<std::size_t>(job.kind())];
    tally.finished += reached;
    tally.last_failed = stopped;
    if (reached && job.kind() == ui::JobKind::Export) {
        note_export_shipped(ui);
        if (const std::optional<fs::path> written = job.output()) note_export_version(s, *written);
    }
    if (job.kind() == ui::JobKind::Play && ui.pending_mark) {
        if (reached) {
            ui.pending_mark->package = job.package();
            record_play_mark(std::move(*ui.pending_mark));
        }
        ui.pending_mark.reset();
    }
}

std::string first_blocking(const PlayUi& ui) {
    const auto why = std::ranges::find(ui.reported, Severity::Blocking, &ui::Issue::severity);
    return why != ui.reported.end() ? why->message : std::string();
}

void tell_play_ending(Shell& s, const PlayUi& ui) {
    if (!ui.unfinished_listed || ui.job->kind() != ui::JobKind::Play || ui.job->stage() != ui::JobStage::Failed) return;
    const std::string why = first_blocking(ui);
    const std::string text = why.empty() || only_for_the_log(s, why) ? std::string("The map did not start. The log says why.") : why;
    if (has_game_log()) message(s, text, "Open the game's log", open_game_log);
    else message(s, text, "Open the Log", [](Shell& sh) { open_window(sh, "help", "log"); });
}

// False while the file is still being made.
bool tell_server_file(Shell& s, const ui::ServerFileJob& job) {
    const ui::ServerFile* file = job.file();
    if (file == nullptr) return false;
    for (const ui::ServerFileNote& note : file->notes) log(s, LogLevel::Info, "On a game server: " + ui::server_note_text(s.controller.document(), note));
    for (const std::string& note : file->game_notes) log(s, LogLevel::Info, "On a game server: " + note);
    if (!file->path.empty()) {
        log(s, LogLevel::Success, "Saved the file for game servers to " + path_utf8(file->path) + ".");
    } else {
        const std::string text = job.map + " has no file for game servers. " + file->why;
        log(s, LogLevel::Warning, text);
        if (!job.cancelled()) message(s, text);
    }
    return true;
}

fs::path exported_list() {
    const fs::path root = echo::app_data_root();
    return root.empty() ? fs::path() : root / "exported_files.tsv";
}

void note_exported_files(Shell& s, const PlayUi& ui) {
    std::vector<fs::path> files;
    if (ui.pc_result.status == ui::TargetStatus::Written) files.push_back(ui.pc_result.path);
    if (ui.quest_result.status == ui::TargetStatus::Written && !ui.quest_result.pack.empty()) files.push_back(ui.quest_result.pack);
    if (files.empty()) return;
    if (const Status noted = dist::note_exported(exported_list(), files, ui.export_identity); !noted.ok() || !noted.diagnostics().empty())
        log(s, LogLevel::Warning, noted.diagnostics().front().message);
}

const char* doing_first(const WaitingExport& wait) { return wait.first_check ? "Checking the map first..." : "Looking for the script tools on this PC"; }

// The answers a Play or Export starts from; asking for them at once would freeze the window for a large map.
bool first_check_done(Shell& s) {
    (void)preflight_findings(s, ui::PreflightIntent::Export, export_map_name_view(s), false);
    return problems_known(s);
}

bool first_check_waits(Shell& s, PlayUi& ui, bool play, std::function<void(Shell&)> then) {
    if (first_check_done(s)) return false;
    ui.looking_for_tools = WaitingExport{.then = std::move(then), .map = s.session().generation(), .first_check = true, .play = play};
    return true;
}

void drop_waiting(Shell& s, PlayUi& ui) {
    const bool        play = ui.waiting->kind == ui::JobKind::Play;
    const std::string why = play ? "Play was still waiting, but another map is open now, so nothing was started."
                                 : path_utf8(ui.waiting->output.filename()) + " was not exported: another map was opened first.";
    ui.waiting.reset();
    ui.refusal = why;
    log(s, LogLevel::Warning, why);
    if (new_layout()) message(s, why);
}

void tick(Shell& s, PlayUi& ui) {
    if (ui.looking_for_tools && ui.looking_for_tools->map != s.session().generation()) {
        message(s, ui.looking_for_tools->play ? "Play was still waiting, but another map is open now, so nothing was started."
                                              : "The export was still waiting, but another map is open now, so nothing was exported.");
        ui.looking_for_tools.reset();
    } else if (ui.looking_for_tools && (ui.looking_for_tools->first_check ? first_check_done(s) : ui::script_compiler_known())) {
        const auto then = std::move(ui.looking_for_tools->then);
        ui.looking_for_tools.reset();
        then(s);
    }
    if (const WaitingStep step = next_step(ui.waiting, must_wait(s), s.session().generation()); step == WaitingStep::Start) {
        WaitingJob waiting = std::move(*ui.waiting);
        ui.waiting.reset();
        start_job(s, ui, waiting.kind, std::move(waiting.output), waiting.untested_game_accepted);
    } else if (step == WaitingStep::OtherMap) {
        drop_waiting(s, ui);
    }
    if (ui.bake_again) {
        ui.bake_again = false;
        if (s.bake) {
            if (const Status started = s.bake->request({bakes::BakeQuality::Final, ui::BakeReason::Manual}); !started.ok())
                log(s, LogLevel::Warning, "The lighting could not be started: " + started.diagnostics().front().message);
        }
    }
    std::erase_if(ui.server_files, [&](const auto& job) { return tell_server_file(s, *job); });
    if (!ui.job) return;
    const bool    over = ui.job->done();   // asked first: what the job adds before it ends is in this update
    ui::JobUpdate update = ui.job->poll();
    if (update.quest.status != ui::TargetStatus::NotAsked) ui.quest_result = update.quest;
    if (update.pc.status != ui::TargetStatus::NotAsked) ui.pc_result = update.pc;
    if (update.server) ui.server_files.push_back(ui.server_file = std::move(update.server));
    ui.all_read = over;
    if (update.quest_report)
        ui::publish_quest_report(update.quest_report, ui::QuestReportKind::Export, ui.job->map_name(), update.quest.path);
    const bool errors = std::ranges::any_of(update.lines, [](const ui::JobLine& line) { return line.level == ui::LineLevel::Error; });
    for (ui::JobLine& line : update.lines) log(s, log_level(line.level), std::move(line.text), line.source);
    if (errors && export_end_is_told()) drop_error_messages();   // else the same failure is told twice
    for (ui::Issue& issue : update.issues) report(s, ui, std::move(issue));
    if (!ui.job_tallied) tally_job(s, ui);
    if (over && !std::exchange(ui.ending_told, true)) {
        tell_play_ending(s, ui);
        if (ui.job->kind() == ui::JobKind::Export) note_exported_files(s, ui);
    }

    // A job's bake lands in the cache and the viewport takes it from there when it is one of the map as it stands, so the
    // badge does not keep asking for a bake the game already has. Nothing is baked for it. Only once the job is over and
    // no game runs: showing it uses the GPU.
    const ui::JobStage stage = ui.job->stage();
    const bool         done = ui.job->done();
    if (stage == ui::JobStage::BakingPreview || stage == ui::JobStage::BakingFinal) {
        ui.saw_bake = true;
    } else if (ui.saw_bake && !done) {
        ui.bake_shipped = true;
    }
    if (!done || ui.monitor->running() || !ui.saw_bake) return;
    const bool shipped = ui.bake_shipped || stage == ui::JobStage::Finished;
    ui.saw_bake = false;
    ui.bake_shipped = false;
    if (shipped && s.bake) s.bake->on_document_changed(std::span<const model::SceneDelta>{});   // no edit: it looks in the cache again
}

fs::path maps_folder_of(const PlayUi& ui) { return dist::maps_folder(game_folder(), ui.settings.maps); }

void rescan_maps_folder(PlayUi& ui) {
    const fs::path folder = maps_folder_of(ui);
    ui.maps_scan = folder.empty() ? dist::MapsScan{} : dist::scan_maps_folder(folder);
}

void refuse(Shell& s, PlayUi& ui, std::string code, std::string message) {
    log(s, LogLevel::Error, message);   // shown at once, in the window in front when there is one
    if (ui.unfinished_listed) ui.refusal = message;
    if (ui.unfinished_listed && (code == "PLAY.NO_GAME" || code == "PLAY.SETUP")) error_message(s, message, "Open Settings", [](Shell& sh) { open_window(sh, "settings", "game"); });
    report(s, ui, {.severity = Severity::Blocking, .code = std::move(code), .message = std::move(message), .of_action = true});
}

void forget_last_job_issues(Shell& s, PlayUi& ui) {
    s.controller.remove_issues_if([&](const ui::Issue& issue) {
        return std::any_of(ui.reported.begin(), ui.reported.end(), [&](const ui::Issue& mine) {
            return mine.code == issue.code && mine.message == issue.message;
        });
    });
    ui.reported.clear();
}

// The Issues panel keeps the errors themselves; the Console gets each sentence, and the "stopped"
// summary the controller adds is remembered so the next job clears it.
void show_validation_refusal(Shell& s, PlayUi& ui, const Status& refused) {
    for (const Diagnostic& d : refused.diagnostics()) {
        log(s, LogLevel::Error, d.message);
        ui.reported.push_back({d.severity, d.code, d.message, {}});
    }
}

bool refuse_on_validation_errors(Shell& s, PlayUi& ui, ui::JobKind kind) {
    const Status refused = s.controller.refuse_on_validation_errors(kind == ui::JobKind::Play ? "Play" : "Export");
    if (refused.ok()) return false;
    show_validation_refusal(s, ui, refused);
    return true;
}

std::string stock_copy_name(Shell& s, const ui::ExportTarget& target) {
    if (autosave_mutant("copy-keeps-stock") && target.replaces) return *target.replaces;
    return ui::stock_copy_name(s.session().settings(), target, [&s](std::string_view n) { return is_stock_name(s, n); });
}

// Save as a copy: the map takes a name of its own and the project is saved (Save As when it never
// was), so Export and Play write the copy and the stock level stays as it is. False: no copy, or the save did not happen.
bool save_stock_copy(Shell& s, PlayUi& ui, const ui::ExportTarget& target) {
    const std::string copy = stock_copy_name(s, target);
    if (copy.empty()) return false;
    std::snprintf(ui.map_name.data(), ui.map_name.size(), "%s", copy.c_str());
    commit_map_name(s, ui);
    save_now(s);   // the job started next waits for a picture still being painted
    if (s.session().dirty()) {
        log(s, LogLevel::Info, "The map is now named " + copy + ", but the project was not saved, so nothing was exported.");
        return false;
    }
    log(s, LogLevel::Info, "Saved as a copy named " + copy + ": Export and Play write " + copy + ", and the stock level "
                               + *target.replaces + " is unchanged.");
    return true;
}

// The stock Quest level an Export with the Quest target replaces on the headset; nullopt: the map loads as its own
// level, <map>_lowspec (the headset appends _lowspec to the name a session asks for).
std::optional<std::string> quest_headset_level(const persist::ProjectSettings& project) {
    // An ordinary export asks nothing: its result says which level the map takes the place of.
    if (!project.quest_export || !project.quest_export->headset_test_pack) return std::nullopt;
    // The shared builder's replace level, from the Quest settings alone: no host copy plan, nothing to refuse.
    persist::ProjectSettings quest_only;
    quest_only.export_targets = project.export_targets;
    quest_only.quest_export = project.quest_export;
    ui::JobRequest request;
    (void)ui::apply_project_export_settings(request, quest_only, {}, {});
    return request.quest_replace_level;
}

// A map may replace a stock level; the user only has to know. Every Export asks unless the panel's
// tick already said yes, and Play says so in the Log. The question also offers Save as a copy. False: the user
// cancelled the Export, or the copy was not saved.
bool confirm_stock_replacement(Shell& s, PlayUi& ui, ui::JobKind kind) {
    const std::string name = map_name(ui);
    const std::string message = stock_replacement_notice(s, kind, name);
    // One question covers both targets; the Quest level is asked about at every Export (QUEST_EXPORT_DESIGN §5.5).
    const std::optional<std::string> headset = kind == ui::JobKind::Export ? quest_headset_level(s.session().settings()) : std::nullopt;
    const std::string quest_line = headset ? quest::quest_stock_replacement_message(*headset, 0) : std::string();
    if (message.empty() && !headset) return true;
    if (message.empty()) {
        if (project_prompts().ask_replace_stock(quest_line + "\n\nExport anyway and replace " + *headset + " on your headset?", false)
            != StockChoice::Replace) {
            log(s, LogLevel::Info, "Export cancelled: " + *headset + " was not replaced on the headset.");
            return false;
        }
        log(s, LogLevel::Warning, quest_line);
        return true;
    }
    const ui::ExportTarget target = ui::export_target(s.session().settings(), name, [&s](std::string_view n) { return is_stock_name(s, n); }).value();
    if (kind == ui::JobKind::Export && (headset || !target.acknowledged_by(ui.replace_acknowledged))) {
        const std::string copy = stock_copy_name(s, target);
        const std::string replaced = *target.replaces + (headset ? " and " + *headset + " on your headset" : std::string());
        std::string question = message + (headset ? "\n" + quest_line : std::string()) + "\n\nExport anyway and replace " + replaced + "?";
        if (!copy.empty()) {
            question += "\n\nSave as a copy saves the project with the map name " + copy + " and exports that, leaving "
                        + *target.replaces + " as it is.";
            if (headset) question += " The Quest export still replaces " + *headset + " on your headset.";
        }
        switch (project_prompts().ask_replace_stock(question, !copy.empty())) {
        case StockChoice::Replace: break;
        case StockChoice::SaveCopy:
            if (!save_stock_copy(s, ui, target)) return false;
            if (headset) log(s, LogLevel::Warning, quest_line);
            return true;
        case StockChoice::Cancel:
            log(s, LogLevel::Info, "Export cancelled: " + replaced + " was not replaced.");
            return false;
        }
    }
    log(s, LogLevel::Warning, message);
    if (headset) log(s, LogLevel::Warning, quest_line);
    return true;
}

// The part of a request that reads no file and copies no script.
Status fill_request(Shell& s, const PlayUi& ui, const std::string& name, ui::JobRequest& request) {
    request.gametype = rules_gametype(s);
    request.export_options.map_name = name;
    request.export_options.gametype = request.gametype;
    request.author = ui.publish.author.empty() ? ui.settings.author : ui.publish.author;
    request.made_with = "EchoConstruct " ECHO_VERSION;
    request.project = ui::map_identity(s.session());
    request.install_root = game_folder();
    request.maps_root = ui.settings.maps;
    request.bake_before_play = ui.settings.bake_before_play;
    request.allow_unbaked_movables = ui.settings.allow_unbaked_movables;
    request.full_rebake_on_export = ui.settings.full_rebake_on_export;
    request.stage_only = ui.settings.stage_only;
    // confirm_stock_replacement asked before every Export that replaces a Quest level; its Cancel ends the export there.
    const Status filled = ui::apply_project_export_settings(request, s.session().settings(), name, s.settings.quest_packages);
    ui::choose_headset_level(request, s.controller, name);
    return filled;
}

// Everything the request takes from the panel, the project and the editor settings, asking nothing. Only the click
// handler's question and refusals stay with start_job.
Result<ui::JobRequest> panel_request(Shell& s, PlayUi& ui, ui::JobKind kind, const std::string& name, fs::path output,
                                     std::chrono::steady_clock::time_point clicked, const fs::path& project, bool replaces_stock) {
    ui::JobRequest request;
    request.kind = kind;
    request.export_options.output = std::move(output);
    request.export_options.force_replace_stock = replaces_stock;   // start_export asked
    request.export_options.publish = ui::export_publish(ui.publish, ui::read_thumbnail(project));
    request.clicked = clicked;
    if (const Status filled = fill_request(s, ui, name, request); !filled.ok())
        return std::vector<Diagnostic>(filled.diagnostics().begin(), filled.diagnostics().end());
    Result<std::vector<std::string>> parsed_args = dist::parse_launch_arguments(ui.settings.launch_args);
    if (!parsed_args.has_value()) return std::vector<Diagnostic>(parsed_args.diagnostics().begin(), parsed_args.diagnostics().end());
    request.launch_args = std::move(parsed_args.value());
    if (const std::optional<std::string>& of_map = s.session().settings().play_launch_args) {
        Result<std::vector<std::string>> parsed_map = dist::parse_launch_arguments(*of_map);
        if (!parsed_map.has_value()) return std::vector<Diagnostic>(parsed_map.diagnostics().begin(), parsed_map.diagnostics().end());
        const std::vector<std::string> left_out = dist::add_map_options(request.launch_args, std::move(parsed_map.value()));
        if (!left_out.empty() && kind == ui::JobKind::Play) {
            std::string text = "This map brings its own start options, and Play left these out:";
            for (const std::string& option : left_out) {
                const bool quotes = option.empty() || option.find_first_of(" \t") != std::string::npos;
                text += quotes ? " \"" + option + "\"" : " " + option;
            }
            text += std::string(". If you want them, type them into \"") + (new_layout() ? "Extra start options" : "Launch arguments") + "\" in Settings.";
            log(s, LogLevel::Warning, text);
            if (new_layout()) message(s, text);
        }
    }
    request.scripts = graph_scripts_for_export(s);
    return request;
}

// Asked once: a yes is kept on this PC for these scripts, not in the project.
bool confirm_scripts_by_others(Shell& s, PlayUi& ui, ui::JobKind kind) {
    const std::string question = ui::scripts_by_others_text(s.session());
    if (question.empty()) return true;
    if (project_prompts().ask_scripts_by_others(question, kind == ui::JobKind::Play)) {
        ui::allow_scripts_by_others(s.session());
        return true;
    }
    ui.refusal = "You have not allowed its scripts by somebody else yet.";
    log(s, LogLevel::Info, std::string(kind == ui::JobKind::Play ? "Play" : "Export") + " was not started: the map has scripts by somebody else.");
    if (new_layout()) message(s, ui.refusal);
    return false;
}

void start_job(Shell& s, PlayUi& ui, ui::JobKind kind, fs::path output, bool untested_game_accepted);

// Asked at the click, before Play waits for any lighting: can the EVR-Runtime in this game play the map?
bool runtime_holds(Shell& s, PlayUi& ui, std::string_view name, bool untested_game_accepted) {
    const bool scripts = ui::has_attached_scripts(s.controller.document(), s.session().graphs().get(), name);
    const std::optional<ui::RuntimeNeed> need = ui::runtime_need(game_folder(), scripts);
    if (!need) return false;
    ui.refusal = need->text;
    log(s, LogLevel::Warning, "Play was not started. " + need->text);
    if (!need->own_build.empty()) {
        ask_own_runtime(s, need->own_build, [untested_game_accepted, map = s.session().generation()](Shell& sh) {
            if (sh.session().generation() == map) start_job(sh, state(), ui::JobKind::Play, {}, untested_game_accepted);
        });
    } else if (need->can_install) {
        ask_for_runtime(s, need->text);
    } else {
        refuse(s, ui, "PLAY.SETUP", need->text);
    }
    return true;
}

void start_job(Shell& s, PlayUi& ui, ui::JobKind kind, fs::path output, bool untested_game_accepted) {
    if (!keep_page_work(s)) return;
    if (kind == ui::JobKind::Play && runtime_holds(s, ui, map_name(ui), untested_game_accepted)) return;
    if (!confirm_scripts_by_others(s, ui, kind)) return;
    if (kind == ui::JobKind::Play) confirm_stock_replacement(s, ui, kind);
    // Nothing bakes or ships without the level's fitted lighting, and the job's bake never runs beside the editor's.
    if (must_wait(s)) {
        log(s, LogLevel::Info, std::string("Waiting for ") + waiting_for(s) + ": " + (kind == ui::JobKind::Play ? "Play" : "Export")
                                   + " starts when that finishes.");
        ui.waiting = WaitingJob{kind, std::move(output), untested_game_accepted, {}, s.session().generation()};
        return;
    }
    const auto clicked = std::chrono::steady_clock::now();
    std::string name = map_name(ui);
    forget_last_job_issues(s, ui);
    drop_error_messages();   // what failed last time is being tried again; the Log keeps it
    ui.refusal.clear();
    if (script::GraphStore* graphs = s.session().graphs().get()) {
        const script::StarterLibrary* library = ui::gamemode::mode_starter_library();
        const script::NodeCatalog*    catalog = library ? ui::script_catalog() : nullptr;
        if (catalog != nullptr) {
            if (const auto built = ui::gamemode::build_mode_for_export(s.controller, *graphs, *library, *catalog)) log(s, LogLevel::Info, *built);
        }
    }
    const auto resume = [&s, &ui, kind, output, untested_game_accepted] { start_job(s, ui, kind, output, untested_game_accepted); };
    const bool may_be_unfinished = ui.unfinished_listed;
    if (!may_be_unfinished) {
        if (refuse_on_validation_errors(s, ui, kind)) {
            if (new_frame()) preflight_holds(s, kind, name, resume);   // the gate lists the reasons and their fixes
            return;
        }
        if (preflight_holds(s, kind, name, resume)) return;
    }
    if (!kfclvl::is_valid_map_name(name)) {
        commit_map_name(s, ui);
        name = map_name(ui);
        if (!kfclvl::is_valid_map_name(name)) {
            return refuse(s, ui, "PLAY.MAP_NAME", "Give the map a name first: lowercase letters, digits and _.");
        }
    }
    Result<ui::ExportTarget> target = ui::export_target(s.session().settings(), name, [&s](std::string_view n) { return is_stock_name(s, n); });
    if (!target.has_value()) {
        const Diagnostic& why = target.diagnostics().front();
        return refuse(s, ui, why.code, why.message);
    }
    name = target.value().written;
    if (const Status pinned = move_scripts_to_shipped_name(s, name); !pinned.ok()) {
        const Diagnostic& why = pinned.diagnostics().front();
        return refuse(s, ui, why.code, why.message);
    }
    keep_publish_current(s, ui);
    for (const ui::PublishNote& note : ui::publish_notes(ui.publish, true)) {
        if (note.blocking) return refuse(s, ui, "PLAY.MAP_INFO", "Map info: " + note.text);
    }
    const fs::path project = ui.publish_for;
    if (kind == ui::JobKind::Export && !project.empty()) {
        ui.publish.version = ui::version_for_export(ui.publish);
        if (Status saved = ui::write_publish_info(project, ui.publish); !saved.ok()) log(s, LogLevel::Warning, saved.diagnostics().front().message);
        if (!ui.has_thumbnail && capture_view_thumbnail(s).ok()) {
            log(s, LogLevel::Info, "Took the map's picture from the viewport; Map info > Use this view takes a new one.");
        }
    }
    Result<ui::JobRequest> built = panel_request(s, ui, kind, name, std::move(output), clicked, project, target.value().replaces.has_value());
    if (!built.has_value()) return refuse(s, ui, built.diagnostics().front().code, built.diagnostics().front().message);
    ui::JobRequest request = std::move(built.value());
    request.allow_unfinished = may_be_unfinished;
    if (kind == ui::JobKind::Export && ui.export_only) request.targets = {ui.export_only->pc, ui.export_only->quest};
    if (kind == ui::JobKind::Play) {
        rescan_maps_folder(ui);
        if (request.install_root.empty()) {
            return refuse(s, ui, "PLAY.NO_GAME", "Echo VR was not found on this PC. Set its folder in Settings, then press Play again.");
        }
        refresh_install_checks();
        if (runtime_holds(s, ui, name, untested_game_accepted)) return;   // again: the map's rules may have become scripts just now
        for (const ui::PartCheck& part : install_checks()) {
            if (!part.ok) return refuse(s, ui, "PLAY.SETUP", part.problem + (ui.unfinished_listed ? "" : " Settings > Game says how to fix it."));
        }
        if (untested_game_accepted || !ui.settings.check_game_version) {
            request.preflight.check_game_version = false;
        } else if (std::vector<std::string> differences = ui::game_version_question(request.install_root, true); !differences.empty()) {
            ui.version_prompt = WaitingJob{kind, request.export_options.output, false, std::move(differences), s.session().generation()};
            return;
        }
    }
    std::optional<ui::PlayMark> mark;
    if (kind == ui::JobKind::Play) {
        request.start = play_start_choice();
        if (play_start_choice().kind == ui::PlayStart::Camera) {
            request.start.at = s.viewport.camera.eye;
            request.start.yaw = s.viewport.camera.yaw;
        }
        ui::PlayInputs inputs = ui::play_inputs(s.controller, request);
        if (std::optional<std::vector<fs::path>> again = ui::play_again_package(last_play_mark(), inputs)) {
            request.reuse_package = std::move(*again);
        }
        mark = ui::PlayMark{};
        mark->journal_position = inputs.done_steps.size();
        mark->document_revision = inputs.edit_revision;
        mark->inputs = std::move(inputs);
        mark->time = std::chrono::system_clock::now();
        mark->document = std::make_shared<const model::Document>(s.controller.document());
    }
    log(s, LogLevel::Info, std::string(kind == ui::JobKind::Play ? "Play" : "Export") + ": '" + name + "'");
    Status refused;
    ui.cleaned_up = false;
    ui.clean_up_told = false;
    ui.saw_bake = false;
    ui.bake_shipped = false;
    ui.job_generation = s.session().generation();
    ui.job_tallied = false;
    ui.quest_result = {};
    ui.pc_result = {};
    ui.server_file = {};
    ui.all_read = false;
    ui.ending_told = false;
    ui.job_targets = {request.targets.pc, request.targets.quest};
    ui.job_revision = s.controller.edit_revision();
    ui.lighting_was_open = !request.bake_before_play && lighting_state(s).step != LightingStep::Done;
    ui.export_project = kind == ui::JobKind::Export ? project : fs::path{};
    ui.export_version = ui.publish.version;
    ui.export_identity = request.project;
    ui.job = s.bake ? ui::start_play_job(s.controller, std::move(request), ui.monitor, refused, *s.bake)
                    : ui::start_play_job(s.controller, std::move(request), ui.monitor, refused);
    ui.pending_mark = ui.job ? std::move(mark) : std::nullopt;
    if (!refused.ok()) show_validation_refusal(s, ui, refused);
}

void draw_version_prompt(Shell& s, PlayUi& ui) {
    static constexpr const char* kTitle = "Echo VR build differs";
    if (ui.version_prompt && ui.version_prompt->map != s.session().generation()) ui.version_prompt.reset();
    if (!ui.version_prompt) return;
    if (!ImGui::IsPopupOpen(kTitle)) ImGui::OpenPopup(kTitle);
    ECHO_TEST_OPEN(kTitle);
    if (!kit::BeginPopupModal(kit::label(kTitle), nullptr, ImGuiWindowFlags_AlwaysAutoResize)) return;
    ImGui::PushTextWrapPos(px(420));
    kit::TextUnformatted("This echovr.exe differs where the map loader hooks in. Patches elsewhere in the exe are fine; "
                           "these are not:");
    for (const std::string& d : ui.version_prompt->differences) kit::BulletText(kit::format("%s", d.c_str()));
    kit::TextUnformatted("Launching may not work or may crash.");
    ImGui::PopTextWrapPos();
    ImGui::Spacing();
    std::optional<WaitingJob> launch;
    if (kit::Button("Launch anyway", kit::Kind::Danger)) {
        launch = std::move(ui.version_prompt);
        ui.version_prompt.reset();
        ImGui::CloseCurrentPopup();
    }
    ImGui::SameLine();
    if (kit::Button("Cancel")) {
        ui.version_prompt.reset();
        ImGui::CloseCurrentPopup();
        log(s, LogLevel::Info, "Play cancelled: echovr.exe differs where the map loader hooks in.");
    }
    ImGui::EndPopup();
    if (launch) start_job(s, ui, launch->kind, std::move(launch->output), true);
}

fs::path pc_file_called(const fs::path& folder, const std::string& map, const std::string& pc_name) {
    const fs::path file = ui::pc_export_file(folder, map);
    return pc_name.empty() ? file : fs::path(file).replace_filename(echo::path_from_utf8(pc_name + std::string(kfclvl::kExtension)));
}

// The exports this map would replace in `folder`, compared with what this PC noted when it wrote them.
bool another_maps_export_in(Shell& s, const fs::path& folder, const std::string& name, const std::string& pc_name, Targets targets, bool ask_when_unknown) {
    const fs::path pc = pc_file_called(folder, name, pc_name);
    const fs::path quest = ui::quest_export_folder(pc.parent_path(), name) / quest::content_pack_file_name(name);
    const auto     another = [&](const fs::path& file, bool when_unknown) {
        const fs::path         list = exported_list();
        const dist::ExportedBy by = dist::exported_by(list, file, ui::map_identity(s.session()));
        if (by == dist::ExportedBy::Unknown) return when_unknown;
        // The map may have been exported before it was first saved.
        return by == dist::ExportedBy::AnotherMap && dist::exported_by(list, file, ui::unsaved_identity(s.session())) != dist::ExportedBy::ThisMap;
    };
    // Older versions only used the map's name, so an unknown file with a typed name isn't this map's own export.
    return (targets.pc && another(pc, ask_when_unknown || !pc_name.empty())) || (targets.quest && another(quest, ask_when_unknown));
}

// The map's own folder, unless the user picked one. A map that was never saved exports into the folder it will be saved in.
// Asks before it replaces another map's export; "Keep both" sets `picked`. Empty: cancelled.
fs::path choose_export_file(Shell& s, PlayUi& ui, Targets targets, fs::path& picked, const std::string& pc_name = {}) {
    const std::string name = map_name(ui);
    if (const auto& scripted = project_prompts().choose_export_file) return scripted(name + ".kfclvl");
    const fs::path& project = s.session().project_path();
    const fs::path  unsaved = ui::own_folder_file(ui::new_maps_dir() / echo::path_from_utf8(name + ".emk2"));
    fs::path        folder = !picked.empty() ? picked : (project.empty() ? unsaved : project).parent_path();
    // Next to the map an unknown file is this map's own export by an older version.
    if (another_maps_export_in(s, folder, name, pc_name, targets, !picked.empty())) {
        fs::path beside;
        for (int n = 2; beside.empty() || another_maps_export_in(s, beside, name, pc_name, targets, true); ++n)
            beside = folder / echo::path_from_utf8(name + " (" + std::to_string(n) + ")");
        switch (project_prompts().ask_replace_exported("Another exported map called " + (pc_name.empty() ? name : pc_name) + " is already in " + path_utf8(folder) +
                                                       ".\n\nReplace it with this map, or keep both? This one then goes into the folder \"" +
                                                       path_utf8(beside.filename()) + "\" there.")) {
            case ExportedChoice::Replace: break;
            case ExportedChoice::KeepBoth: picked = folder = beside; break;
            case ExportedChoice::Cancel: return {};
        }
    }
    const fs::path file = pc_file_called(folder, name, pc_name);
    ui.settings.export_dir = file.parent_path().parent_path();
    save_play_settings();
    return file;
}

// Every Export, from the menu or the toolbar, re-checks reflection-probe coverage.
void start_export(Shell& s, PlayUi& ui) {
    if (!confirm_stock_replacement(s, ui, ui::JobKind::Export)) return;
    refresh_probe_coverage(s);
    const persist::ExportTargets targets = s.session().settings().export_targets.value_or(persist::ExportTargets{});
    fs::path                     next_to_map;
    if (fs::path file = choose_export_file(s, ui, {targets.pc, targets.quest}, next_to_map); !file.empty()) start_job(s, ui, ui::JobKind::Export, std::move(file));
}

// Why Play or Export is off: no level, or a job already running.
const char* job_block_reason(bool open) { return open ? "A Play or Export is already running" : ui_text("topbar.no_level"); }

bool button(const char* icon, const char* label, const char* key, bool primary, bool enabled, bool icon_only = false,
            const char* why_not = nullptr) {
    char text[96];
    std::snprintf(text, sizeof text, icon_only ? "%s##%s" : "%s  %s", icon, label);
    const char* reason = enabled ? nullptr : why_not != nullptr ? why_not : "Not available while this runs";
    return kit::Button(ui::shown_text(text), primary ? kit::Kind::Primary : kit::Kind::Secondary, kit::Size::Md, ui::shown_text(key), ui::shown_text(reason));
}

float button_width(const char* icon, const char* label, bool icon_only = false, bool primary = false) {
    char text[96];
    std::snprintf(text, sizeof text, icon_only ? "%s" : "%s  %s", icon, label);
    return kit::ButtonWidth(text, primary ? kit::Kind::Primary : kit::Kind::Secondary);
}

std::string seconds_text(double ms) {
    char text[32];
    std::snprintf(text, sizeof text, "%.1f s", ms / 1000.0);
    return text;
}

// "Exporting the map  3.2 s" while a job runs; after it, what it ended with.
std::string job_status(const ui::PlayJob& job) {
    const ui::JobStage stage = job.stage();
    std::string        text(ui::stage_name(stage));
    if (job.cancelling() && !job.done()) text = "Cancelling";
    const bool playing = stage == ui::JobStage::Launching || stage == ui::JobStage::Loading || stage == ui::JobStage::InGame;
    const std::string note = job.lighting_note();
    if (!note.empty() && (playing || stage == ui::JobStage::BakingFinal)) text = note;
    if (const std::string who = job.gpu_wait(); !who.empty() && !job.cancelling()) text = "Waiting for the GPU: " + who + " is using it";
    const ui::JobTimings t = job.timings();
    if (stage == ui::JobStage::InGame && t.in_game) return text + "  (" + seconds_text(*t.in_game) + ")";
    return text;
}

// The toolbar's stop control: before the game starts it cancels, afterwards it closes the game.
const char* stop_label(const PlayUi& ui) {
    const ui::JobStage stage = ui.job->stage();
    return stage == ui::JobStage::Loading || stage == ui::JobStage::InGame ? "Stop" : "Cancel";
}

// ── Play panel sections ────────────────────────────────────────────────────────────────────────

void section_title(const char* text) {
    kit::PushFont(kit::Font::Title);
    kit::TextUnformatted(kit::gated_text(text));
    kit::PopFont();
}

void dim_text(const std::string& text) {
    ImGui::PushStyleColor(ImGuiCol_Text, tok::text_dim);
    kit::TextWrapped(kit::format("%s", text.c_str()));
    ImGui::PopStyleColor();
}

void coloured_icon(const char* icon, ImU32 colour) {
    ImGui::PushStyleColor(ImGuiCol_Text, colour);
    kit::TextUnformatted(kit::text(icon));
    ImGui::PopStyleColor();
    ImGui::SameLine();
}

void draw_map_fields(Shell& s, PlayUi& ui) {
    const float label_w = px(96);
    ImGui::AlignTextToFramePadding();
    kit::TextUnformatted("Map name");
    ImGui::SameLine(label_w);
    ImGui::SetNextItemWidth(-FLT_MIN);
    kit::BeginDisabled(job_running(ui), "why.play.running");
    kit::InputText(kit::label("##map_name"), ui.map_name.data(), ui.map_name.size(), ImGuiInputTextFlags_CallbackCharFilter, map_name_char);
    if (ImGui::IsItemDeactivatedAfterEdit()) commit_map_name(s, ui);
    kit::EndDisabled();
    item_tooltip("play.map_name");
    const std::string name = map_name(ui);
    if (!kfclvl::is_valid_map_name(name)) {
        ImGui::PushStyleColor(ImGuiCol_Text, tok::error);
        kit::TextWrapped(kit::format("%s", ui_text("play.map_name_invalid")));
        ImGui::PopStyleColor();
    } else if (s.session().is_open()) {
        if (s.session().settings().export_targets.value_or(persist::ExportTargets{}).quest) {
            if (!new_layout()) shell::draw_quest_report_summary(s);
            if (const std::optional<std::string> headset = quest_headset_level(s.session().settings())) {
                ImGui::PushStyleColor(ImGuiCol_Text, tok::warn);
                kit::TextWrapped(kit::format("%s", quest::quest_stock_replacement_message(*headset, 0).c_str()));
                ImGui::PopStyleColor();
            }
        }
        // R4: a stock name replaces that level for everyone who installs the map; the tick saves Export's question. A hosted
        // level is written under the sub-level it replaces, so the tick is for that name.
        Result<ui::ExportTarget> target = ui::export_target(s.session().settings(), name, [&s](std::string_view n) { return is_stock_name(s, n); });
        if (target.has_value() && target.value().replaces) {
            const ui::ExportTarget& t = target.value();
            ImGui::PushStyleColor(ImGuiCol_Text, tok::warn);
            kit::TextWrapped(kit::format("%s", t.warning.c_str()));
            ImGui::PopStyleColor();
            dim_text("Unticked, Export asks before it replaces it. Play's test copy goes only to maps\\.testmap, which only a test launch reads.");
            bool acknowledged = ui.replace_acknowledged == t.written;
            kit::BeginDisabled(job_running(ui), "why.play.running");
            if (kit::Checkbox(kit::label(t.ack_label.c_str()), &acknowledged)) ui.replace_acknowledged = acknowledged ? t.written : std::string();
            if (const std::string copy = stock_copy_name(s, t); !copy.empty()) {
                if (kit::Button("Save as a copy")) save_stock_copy(s, ui, t);
                ImGui::SameLine();
                dim_text("Saves the project with the map name " + copy + ", so Export and Play leave " + t.written + " as it is.");
            }
            kit::EndDisabled();
        } else if (!target.has_value()) {
            ImGui::PushStyleColor(ImGuiCol_Text, tok::error);
            kit::TextWrapped(kit::format("%s", target.diagnostics().front().message.c_str()));
            ImGui::PopStyleColor();
        }
    }

    ImGui::AlignTextToFramePadding();
    kit::TextUnformatted("Game mode");
    ImGui::SameLine(label_w);
    ImGui::SetNextItemWidth(px(160));
    kit::BeginDisabled(job_running(ui), "why.play.running");
    // The same setting as Level & Rules > Game mode: one place decides the -gametype.
    const model::gameplay::Preset& mode = rules_preset(s);
    if (kit::BeginCombo(kit::label("##game_mode"), kit::opt_text(mode.label.data()))) {
        for (const model::gameplay::Preset& p : model::gameplay::presets()) {
            if (kit::Selectable(kit::label(p.label.data()), p.mode == mode.mode)) s.controller.set_level_mode(p.key);
        }
        ImGui::EndCombo();
    }
    kit::EndDisabled();
    item_tooltip("play.game_mode");
}

fs::path choose_picture_file() {
    wchar_t       file[MAX_PATH] = L"";
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof ofn;
    ofn.hwndOwner = GetActiveWindow();
    ofn.lpstrFilter = L"PNG picture (*.png)\0*.png\0";
    ofn.lpstrFile = file;
    ofn.nMaxFile = MAX_PATH;
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    return GetOpenFileNameW(&ofn) ? fs::path(file) : fs::path{};
}

void report_picture(Shell& s, const Status& set) {
    if (set.ok()) log(s, LogLevel::Info, "The map's picture is set; every Export ships it.");
    else log(s, LogLevel::Warning, set.diagnostics().front().message);
}

// What players see about the map: every Export writes these into the map file.
void draw_map_info(Shell& s, PlayUi& ui) {
    section_title("Map info");
    keep_publish_current(s, ui);
    if (ui.publish_for.empty()) {
        dim_text(ui_text("publish.save_first"));
        return;
    }
    const float label_w = px(96);
    bool        edited = false;
    kit::BeginDisabled(job_running(ui), "why.play.running");

    ImGui::AlignTextToFramePadding();
    kit::TextUnformatted("Title");
    ImGui::SameLine(label_w);
    ImGui::SetNextItemWidth(-FLT_MIN);
    kit::InputText(kit::label("##publish_title"), ui.title.data(), ui.title.size());
    edited |= ImGui::IsItemDeactivatedAfterEdit();
    item_tooltip("publish.title");

    ImGui::AlignTextToFramePadding();
    kit::TextUnformatted("Author");
    ImGui::SameLine(label_w);
    ImGui::SetNextItemWidth(-FLT_MIN);
    kit::InputText(kit::label("##publish_author"), ui.author.data(), ui.author.size());
    edited |= ImGui::IsItemDeactivatedAfterEdit();
    item_tooltip("publish.author");

    ImGui::AlignTextToFramePadding();
    kit::TextUnformatted("Version");
    ImGui::SameLine(label_w);
    ImGui::SetNextItemWidth(px(80));
    kit::InputText(kit::label("##publish_version"), ui.version.data(), ui.version.size(), ImGuiInputTextFlags_CharsNoBlank);
    edited |= ImGui::IsItemDeactivatedAfterEdit();
    item_tooltip("publish.version");
    ImGui::SameLine();
    edited |= kit::Checkbox(kit::label("Next version on each Export"), &ui.publish.auto_bump);
    item_tooltip("publish.auto_bump");

    kit::TextUnformatted("Description");
    kit::InputTextMultiline(kit::label("##publish_description"), ui.description.data(), ui.description.size(),
                              ImVec2(-FLT_MIN, ImGui::GetTextLineHeightWithSpacing() * 4));
    edited |= ImGui::IsItemDeactivatedAfterEdit();
    item_tooltip("publish.description");

    ImGui::AlignTextToFramePadding();
    kit::TextUnformatted("Tags");
    ImGui::SameLine(label_w);
    ImGui::SetNextItemWidth(-FLT_MIN);
    kit::InputText(kit::label("##publish_tags"), ui.tags.data(), ui.tags.size());
    edited |= ImGui::IsItemDeactivatedAfterEdit();
    item_tooltip("publish.tags");
    if (edited) save_publish(s, ui);

    ImGui::AlignTextToFramePadding();
    kit::TextUnformatted("Picture");
    ImGui::SameLine(label_w);
    if (kit::Button("Use this view")) report_picture(s, capture_view_thumbnail(s));
    item_tooltip("publish.use_view");
    ImGui::SameLine();
    if (kit::Button("Choose a picture")) {
        if (const fs::path picked = choose_picture_file(); !picked.empty()) report_picture(s, ui::set_thumbnail_from_file(ui.publish_for, picked));
    }
    item_tooltip("publish.choose_picture");
    kit::EndDisabled();

    for (const ui::PublishNote& note : ui::publish_notes(ui.publish, ui.has_thumbnail)) {
        if (!note.blocking) {
            dim_text(note.text);
            continue;
        }
        ImGui::PushStyleColor(ImGuiCol_Text, tok::error);
        kit::TextWrapped(kit::format("%s", note.text.c_str()));
        ImGui::PopStyleColor();
    }
}

void draw_actions(Shell& s, PlayUi& ui) {
    const bool open = s.session().is_open();
    const bool busy = job_running(ui) || ui.monitor->running();
    if (ui.looking_for_tools) {
        if (button(ICON_LC_CIRCLE_X, "Cancel", "play.cancel", false, true)) stop_job(s);
        ImGui::SameLine();
        dim_text(doing_first(*ui.looking_for_tools));
        return;
    }
    if (ui.waiting) {
        const char* what = waiting_for(s);
        if (button(ICON_LC_CIRCLE_X, "Cancel", "play.cancel", false, true)) {
            ui.waiting.reset();
            log(s, LogLevel::Info, std::string("Stopped waiting for ") + what + "; nothing was started.");
        }
        ImGui::SameLine();
        dim_text(std::string("Waiting for ") + what);
        return;
    }
    if (busy) {
        const bool in_game = ui.job && (ui.job->stage() == ui::JobStage::Loading || ui.job->stage() == ui::JobStage::InGame);
        if (button(ICON_LC_CIRCLE_STOP, in_game ? "Stop game" : "Cancel", in_game ? "play.stop" : "play.cancel", false,
                   ui.job && !ui.job->cancelling(), false, "Cancelling")) {
            ui.job->cancel();
        }
        if (ui.job && ui.job->can_play_without_bake()) {
            ImGui::SameLine();
            if (button(ICON_LC_PLAY, "Play without finishing the lighting", "play.without_bake", false, true)) {
                ui.job->play_without_bake();
            }
        }
    } else {
        if (button(ICON_LC_PLAY, "Play", "toolbar.play", true, open, false, job_block_reason(open))) {
            start_job(s, ui, ui::JobKind::Play, {});
        }
    }
    ImGui::SameLine();
    if (button(ICON_LC_PACKAGE, "Export...", "toolbar.export", false, open && !job_running(ui), false, job_block_reason(open))) {
        start_export(s, ui);
    }
    draw_bake_before_play();
    if (const std::size_t blocking = problems_blocking(s); blocking > 0) {
        kit::ChipF(kit::Tone::Error, "%zu blocking %s", blocking, blocking == 1 ? "problem" : "problems");
        ImGui::SameLine();
        if (kit::Button("Go to", kit::Kind::Secondary, kit::Size::Sm, "play.go_to_problems")) open_problems_panel();
    }
}

void draw_play_start(Shell& s, PlayUi& ui) {
    static const ui::UserText kStarts[] = {"The level's spawn points", "Where the camera is", "A spawn point I choose"};
    int chosen = play_start_choice().kind;
    ImGui::SetNextItemWidth(px(220));
    if (kit::Combo(kit::label("Start from"), &chosen, kStarts)) play_start_choice().kind = static_cast<ui::PlayStart::Kind>(chosen);
    item_tooltip("play.start_from");
    if (play_start_choice().kind == ui::PlayStart::Spawn) {
        if (ui.spawns_revision != s.controller.edit_revision() || ui.spawns_generation != s.session().generation()) {
            ui.spawns = ui::play_start_spawns(s.session().document());
            ui.spawns_revision = s.controller.edit_revision();
            ui.spawns_generation = s.session().generation();
        }
        const ui::ObjectRefIndex& refs = ui::object_refs();
        const auto label_of = [&refs](const ui::SpawnChoice& spawn) {
            const ui::ObjectRef* ref = refs.by_actor(spawn.actor);
            return (ref ? ref->label : std::string("Spawn point")) + " (team " + std::string(spawn.team_name) + ")";
        };
        const auto picked = std::find_if(ui.spawns.begin(), ui.spawns.end(), [](const ui::SpawnChoice& c) { return c.actor == play_start_choice().spawn; });
        const std::string preview = picked != ui.spawns.end() ? label_of(*picked) : std::string("Choose a spawn point");
        ImGui::SetNextItemWidth(px(220));
        if (kit::BeginCombo(kit::label("Spawn point"), kit::opt_text(preview.c_str()))) {
            for (const ui::SpawnChoice& spawn : ui.spawns) {
                ImGui::PushID(static_cast<int>(static_cast<u32>(spawn.actor)));
                if (kit::Selectable(kit::label(label_of(spawn).c_str()), spawn.actor == play_start_choice().spawn)) play_start_choice().spawn = spawn.actor;
                ImGui::PopID();
            }
            if (ui.spawns.empty()) kit::TextDisabled("The level has no team spawn points.");
            ImGui::EndCombo();
        }
    }
    if (const std::string_view chip = ui::play_start_chip(play_start_choice().kind); !chip.empty()) {
        kit::Chip(ui::shown_text(std::string(chip).c_str()), kit::Tone::Info);
        if (play_start_choice().kind == ui::PlayStart::Camera) dim_text("Only this Play's copy of the level moves; the project and Export are unchanged.");
    }
}

struct Step {
    const char*           label;
    std::optional<double> at;
};

void draw_progress(Shell& s, PlayUi& ui) {
    if (!ui.job) {
        dim_text(ui_text("play.idle"));
        return;
    }
    const ui::PlayJob&   job = *ui.job;
    const ui::JobTimings t = job.timings();
    const ui::JobStage   stage = job.stage();
    std::vector<Step>    steps{{"Export", t.exported}};
    if (job.kind() == ui::JobKind::Play) {
        steps.insert(steps.end(), {{"Install", t.installed}, {"Start Echo VR", t.launched}, {"Map loaded", t.map_loaded}, {"In game", t.in_game}});
    }
    // The first step without a time is the one under way, unless the job has ended.
    bool current_marked = false;
    for (const Step& step : steps) {
        if (step.at) {
            coloured_icon(ICON_LC_CIRCLE_CHECK, tok::ok);
            kit::TextUnformatted(kit::text(step.label));
            ImGui::SameLine(px(180));
            kit::PushFont(kit::Font::Mono);
            kit::TextUnformatted(kit::text(seconds_text(*step.at).c_str()));
            kit::PopFont();
            continue;
        }
        if (!current_marked) {
            current_marked = true;
            if (stage == ui::JobStage::Failed) {
                coloured_icon(ICON_LC_CIRCLE_X, tok::error);
            } else if (stage == ui::JobStage::Cancelled || stage == ui::JobStage::Finished) {
                coloured_icon(ICON_LC_CIRCLE_DASHED, tok::text_disabled);
            } else {
                coloured_icon(ICON_LC_LOADER, tok::accent);
            }
        } else {
            coloured_icon(ICON_LC_CIRCLE_DASHED, tok::text_disabled);
        }
        ImGui::PushStyleColor(ImGuiCol_Text, tok::text_dim);
        kit::TextUnformatted(kit::text(step.label));
        ImGui::PopStyleColor();
    }

    ImGui::Spacing();
    const ImU32 colour = stage == ui::JobStage::Failed      ? tok::error
                         : stage == ui::JobStage::Cancelled ? tok::warn
                         : job.done() || stage == ui::JobStage::InGame ? tok::ok
                                                                         : tok::text;
    ImGui::PushStyleColor(ImGuiCol_Text, colour);
    kit::TextUnformatted(kit::text(job_status(job).c_str()));
    ImGui::PopStyleColor();
    if (stage == ui::JobStage::Failed) {
        if (const char* fix = play_failure_fix(ui.reported)) {
            kit::BeginBanner(kit::Tone::Error, ui::shown_text(ui_text("play.plugin_not_loaded")));
            kit::TextWrapped(kit::format("%s", fix));
            if (kit::Button("Show Game setup", kit::Kind::Secondary, kit::Size::Sm, "play.show_setup")) ui.show_setup = true;
            kit::EndBanner();
        } else {
            dim_text(ui_text("play.failed_hint"));
        }
    }
    if (const std::string fallback = job.lighting_fallback(); !fallback.empty() && stage != ui::JobStage::Failed) {
        kit::BeginBanner(kit::Tone::Warn, "Shipped with simpler lighting");
        kit::TextWrapped(kit::format("%s", fallback.c_str()));
        const char* cannot = ui::machine_can_bake() ? nullptr : "This PC's graphics card has no ray tracing, so it can't finish the lighting.";
        if (kit::Button("Try again", kit::Kind::Primary, kit::Size::Sm, nullptr, ui::shown_text(cannot))) ui.bake_again = true;
        kit::EndBanner();
    }

    if (job.kind() == ui::JobKind::Export && stage == ui::JobStage::Finished) {
        if (const std::vector<UncheckedPart> unchecked = job.unchecked(); !unchecked.empty()) {
            std::size_t scripts = 0;
            for (std::size_t i = 0; i < unchecked.size(); ++i) scripts += i == 0 || unchecked[i].graph != unchecked[i - 1].graph;
            ImGui::PushStyleColor(ImGuiCol_Text, tok::warn);
            kit::TextWrapped(kit::format("Exported with %zu unchecked parts in %zu scripts (listed in the job's log).", unchecked.size(), scripts));
            ImGui::PopStyleColor();
        }
        if (const std::optional<fs::path> file = job.output()) {
            const ui::ExportShareInfo share = ui::export_share_info(*file);
            dim_text(share.location);
            dim_text(share.needs);
            static std::string copied;
            if (button(ICON_LC_FOLDER_OPEN, "Show the exported file", "play.show_exported_file", false, true)) {
                const std::wstring select = L"/select,\"" + file->wstring() + L"\"";
                ShellExecuteW(nullptr, L"open", L"explorer.exe", select.c_str(), nullptr, SW_SHOWNORMAL);
            }
            ImGui::SameLine();
            if (button(ICON_LC_COPY, "Copy path", "play.show_in_folder", false, true)) {
                ImGui::SetClipboardText(share.location.c_str());
                copied = share.location;
            }
            if (copied == share.location) dim_text("Path copied to the clipboard.");
        }
    }
    if (job.kind() == ui::JobKind::Play) {
        if (job.reused_package()) dim_text("No changes since the last Play: starting the same map.");
        const std::optional<fs::path> game_log = job.game_log();
        if (button(ICON_LC_FILE_TEXT, "Open game log", "play.open_game_log", false, game_log.has_value(), false,
                   "The game has not written its log yet; it appears once Echo VR starts")) {
            ShellExecuteW(nullptr, L"open", game_log->c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        }
        draw_what_to_check(s);
    }
}

void draw_setup(PlayUi&) {
    const fs::path game = game_folder();
    if (game.empty()) {
        coloured_icon(ICON_LC_CIRCLE_X, tok::error);
        kit::TextWrapped(kit::format("%s", ui_text("play.no_game")));
        return;
    }
    if (!new_layout()) dim_text(game_discovery().source == ui::GameSource::Saved ? "Echo VR: " + utf8(game) : "Echo VR (found automatically): " + utf8(game));
    for (const ui::PartCheck& part : install_checks()) {
        coloured_icon(part.ok ? ICON_LC_CIRCLE_CHECK : ICON_LC_CIRCLE_X, part.ok ? tok::ok : tok::error);
        kit::TextUnformatted(kit::text(part.name.c_str()));
        if (part.ok) continue;
        ImGui::Indent(px(22));
        kit::TextWrapped(kit::format("%s", part.problem.c_str()));
        ImGui::Unindent(px(22));
    }
    if (button(ICON_LC_REFRESH_CW, "Check again", "play.check_again", false, true)) {
        refresh_install_checks();
    }
}

// D2c section 10.7: what the loader will refuse or skip in the maps folder. Nothing here blocks.
void draw_maps_folder(PlayUi& ui) {
    if (!ui.maps_scan) rescan_maps_folder(ui);
    const dist::MapsScan& scan = *ui.maps_scan;
    if (scan.empty() && ui.maps_move_result.empty()) return;
    if (!new_layout()) section_title("Maps folder");   // the Settings window has its own
    for (const dist::RefusedMap& refused : scan.refused) {
        ImGui::PushID(utf8(refused.file).c_str());
        ImGui::PushStyleColor(ImGuiCol_Text, tok::warn);
        kit::TextWrapped(kit::format("%s", utf8(refused.file.filename()).c_str()));
        ImGui::PopStyleColor();
        dim_text(refused.reason);
        if (button(ICON_LC_FOLDER_OPEN, "Show folder", "play.show_in_folder", false, true)) {
            const std::wstring args = L"/select,\"" + refused.file.wstring() + L"\"";
            ShellExecuteW(nullptr, L"open", L"explorer.exe", args.c_str(), nullptr, SW_SHOWNORMAL);
        }
        ImGui::SameLine();
        if (kit::Button("Move to maps\\old")) {
            const Result<fs::path> moved = dist::move_map_to_old(refused.file);
            ui.maps_move_result = moved.has_value() ? "Moved to " + utf8(moved.value()) + "."
                                                    : moved.diagnostics().front().message;
            ui.maps_scan.reset();
            if (moved.has_value()) nevr::write_maps_index(refused.file.parent_path().parent_path(), {});
        }
        ImGui::PopID();
    }
    for (const dist::ShadowedMaps& group : scan.shadowed) {
        std::string losers;
        for (const fs::path& loser : group.losers) losers += (losers.empty() ? "" : ", ") + utf8(loser.filename());
        ImGui::PushStyleColor(ImGuiCol_Text, tok::warn);
        kit::TextWrapped(kit::format("%s", ("Two or more files are for the level " + group.level + ": the game uses " + utf8(group.winner.filename()) +
                                  " and does not load " + losers + ".").c_str()));
        ImGui::PopStyleColor();
    }
    if (!ui.maps_move_result.empty()) dim_text(ui.maps_move_result);
    if (kit::Button("Check the maps folder again")) {
        ui.maps_move_result.clear();
        ui.maps_scan.reset();
    }
    ImGui::Separator();
}

void draw_play_panel(Shell& s) {
    PlayUi& ui = state();
    load_settings(ui);
    draw_maps_folder(ui);
    if (!s.session().is_open()) {
        empty_hint(ICON_LC_PLAY, ui_text("play.empty"));
        return;
    }
    keep_map_name_current(s, ui);
    draw_map_fields(s, ui);
    ImGui::Spacing();
    draw_actions(s, ui);
    draw_play_start(s, ui);
    install_publish_hooks(s);
    ImGui::Separator();
    draw_map_info(s, ui);
    ImGui::Separator();
    section_title("Progress");
    draw_progress(s, ui);
    ImGui::Separator();
    section_title("Changes since the last Play");
    draw_play_changes(s);
    ImGui::Separator();
    if (ui.show_setup) {
        ImGui::SetScrollHereY(0.f);
        ui.show_setup = false;
    }
    section_title("Game setup");
    draw_setup(ui);
}

const PanelRegistration kPlayPanel{{
    .id = "Play",
    .title = "Play",
    .icon = ICON_LC_GAMEPAD_2,
    .slot = DockSlot::RightLower,
    .order = 3,
    .body = draw_play_panel,
}};

}  // namespace

PlaySettings& play_settings() {
    load_settings(state());
    return state().settings;
}

void draw_install_setup(Shell&) { draw_setup(state()); }

void stop_play_job() {
    const std::unique_ptr<ui::PlayJob> job = std::move(state().job);
    const bool                         test_taken_out = !job || job->close();
    if (const std::string maps = ui::finish_server_files(std::chrono::seconds(10)); !maps.empty())
        tell_in_box(nullptr,
                    L"The file for game servers was not finished: " + path_from_utf8(maps).wstring() +
                        L".\n\nThe map file is fine. If a server needs its file, export the map once more.",
                    MB_ICONINFORMATION | MB_SETFOREGROUND);
    if (test_taken_out) return;
    tell_in_box(nullptr,
                state().monitor->running()
                    ? L"Echo VR didn't close, so the map you tested is still in the game.\n\n"
                      L"Close Echo VR, then start EchoConstruct once more before you play online. It takes the map out."
                    : L"Something from your test is still in the game folder, because a file there is in use or can't be changed.\n\n"
                      L"Start EchoConstruct once more before you play online. It takes the rest out.",
                MB_ICONWARNING | MB_SETFOREGROUND);
}

void end_play_for_shutdown() {
    const auto& job = state().job;
    if (job && (job->stage() == ui::JobStage::Loading || job->stage() == ui::JobStage::InGame)) job->close();
}


bool play_job_busy() { return state().job && !state().job->done(); }

std::optional<ui::ExportOutcome> last_export_outcome() {
    const PlayUi& ui = state();
    if (!ui.job || ui.job->kind() != ui::JobKind::Export) return ui::ExportOutcome{};
    if (!ui.all_read) return std::nullopt;
    return ui::ExportOutcome{ui.job->stage(), ui.quest_result};
}

JobTally job_tally(Shell& s, ui::JobKind kind) {
    const PlayUi& ui = state();
    if (ui.tally_generation != s.session().generation()) return {};
    return ui.tally[static_cast<std::size_t>(kind)];
}

void draw_bake_before_play() {
    PlaySettings& settings = play_settings();
    if (kit::Checkbox(kit::label("Bake before Play"), &settings.bake_before_play)) save_play_settings();
    item_tooltip("play.bake_before_play");
}

void draw_full_rebake_on_export() {
    PlaySettings& settings = play_settings();
    if (kit::Checkbox(kit::label("Full re-bake on export"), &settings.full_rebake_on_export)) save_play_settings();
    item_tooltip("export.full_rebake");
}

void save_play_settings() {
    const PlaySettings& settings = play_settings();
    std::ofstream out(settings_path(), std::ios::trunc);
    if (!out) return;
    out << "game=" << utf8(settings.game) << "\n";
    out << "author=" << settings.author << "\n";
    out << "export_dir=" << utf8(settings.export_dir) << "\n";
    out << "bake_before_play=" << (settings.bake_before_play ? 1 : 0) << "\n";
    out << "allow_unbaked_movables=" << (settings.allow_unbaked_movables ? 1 : 0) << "\n";
    out << "full_rebake_on_export=" << (settings.full_rebake_on_export ? 1 : 0) << "\n";
    out << "check_game_version=" << (settings.check_game_version ? 1 : 0) << "\n";
    out << "own_runtime=" << settings.own_runtime << "\n";
    out << "launch_args=" << settings.launch_args << "\n";
}

void draw_launch_args_setting(Shell& s) {
    PlaySettings& settings = play_settings();
    static std::string error;
    const auto field = [](const char* id, std::string& text) {
        std::array<char, 512> buffer{};
        std::snprintf(buffer.data(), buffer.size(), "%s", text.c_str());
        ImGui::SetNextItemWidth(px(360));
        kit::InputText(kit::label(id), buffer.data(), buffer.size());
        if (!ImGui::IsItemDeactivatedAfterEdit()) return false;
        text = buffer.data();
        return true;
    };
    const auto checked = [](const std::string& text) {
        const Result<std::vector<std::string>> parsed = dist::parse_launch_arguments(text);
        error = parsed.has_value() ? std::string() : parsed.diagnostics().front().message;
        return parsed.has_value();
    };
    ImGui::AlignTextToFramePadding();
    kit::TextUnformatted("Launch arguments");
    ImGui::SameLine(px(120));
    std::string global = settings.launch_args;
    if (field("##launch_args", global) && checked(global)) {
        settings.launch_args = global;
        save_play_settings();
    }
    item_tooltip("settings.launch_args");
    if (s.session().is_open()) {
        const std::optional<std::string>& own = s.session().settings().play_launch_args;
        bool overrides = own.has_value();
        if (kit::Checkbox(kit::label("This project adds its own launch arguments"), &overrides)) {
            s.session().set_play_launch_args(overrides ? std::optional<std::string>("") : std::nullopt);
        }
        item_tooltip("settings.project_launch_args");
        if (own) {
            ImGui::SameLine();
            std::string text = *own;
            if (field("##project_launch_args", text) && checked(text)) s.session().set_play_launch_args(text);
        }
    }
    if (!error.empty()) {
        ImGui::PushStyleColor(ImGuiCol_Text, tok::error);
        kit::TextWrapped(kit::format("%s", error.c_str()));
        ImGui::PopStyleColor();
    }
}

void draw_game_version_check_setting() {
    PlaySettings& settings = play_settings();
    bool          skip = !settings.check_game_version;
    if (kit::Checkbox(kit::label("Don't check the game version"), &skip)) {
        settings.check_game_version = !skip;
        save_play_settings();
    }
    item_tooltip("settings.check_game_version");
}

void draw_unbaked_movables_setting() {
    PlaySettings& settings = play_settings();
    if (kit::Checkbox(kit::label("Allow unbaked imports as movables (experimental)"), &settings.allow_unbaked_movables)) {
        save_play_settings();
    }
    item_tooltip("settings.allow_unbaked_movables");
}

namespace {

// FWR-34: self-tests never find or launch the real game. A self-test run is the rule app_main uses to forbid game
// launches; --selftest-no-game in such a run makes discovery look nowhere from its first call on.
struct SelftestLaunch {
    bool selftest = false;
    bool no_game  = false;
    bool startup_unhidden = false;   // must-fail fw_nogame_startup_unhidden
};

const SelftestLaunch& selftest_launch() {
    static const SelftestLaunch launch = [] {
        SelftestLaunch out;
        int            count = 0;
        wchar_t**      argv  = CommandLineToArgvW(GetCommandLineW(), &count);
        if (argv == nullptr) return out;
        for (int i = 1; i < count; ++i) {
            const std::wstring_view arg = argv[i];
            out.no_game  = out.no_game || arg == L"--selftest-no-game";
            out.startup_unhidden = out.startup_unhidden || (arg == L"--fw-nogame-mutant" && i + 1 < count && std::wstring_view(argv[i + 1]) == L"startup-unhidden");
            out.selftest = out.selftest || arg.starts_with(L"--selftest") || arg.ends_with(L"-selftest");
        }
        LocalFree(argv);
        return out;
    }();
    return launch;
}

std::optional<ui::GameSearchPlaces> g_selftest_places;   // set: discovery searches these alone

}  // namespace

fs::path detected_game_folder() {
    PlayUi& ui = state();
    load_settings(ui);
    if (!g_selftest_places && selftest_game_hidden()) {
        // The must-fail searches a decoy library, never the real ones, so even it cannot find the game (FWR-34).
        g_selftest_places = selftest_launch().startup_unhidden
                                ? ui::GameSearchPlaces{{}, {fs::temp_directory_path() / "fw_nogame_decoy_library"}, {}}
                                : ui::GameSearchPlaces{};
    }
    ui.discovery = ui::discover_game(g_selftest_places ? *g_selftest_places : ui::game_search_places(ui.settings.game));
    ui.discovered_for = ui.settings.game;
    ui.checks_stale = true;
    return ui.discovery->folder.value_or(fs::path{});
}

const ui::GameDiscovery& game_discovery() {
    PlayUi& ui = state();
    load_settings(ui);
    if (!ui.discovery || ui.discovered_for != ui.settings.game) detected_game_folder();
    return *ui.discovery;
}

const fs::path& game_folder() {
    static const fs::path none;
    const std::optional<fs::path>& found = game_discovery().folder;
    return found ? *found : none;
}

bool selftest_game_hidden() { return selftest_launch().selftest && selftest_launch().no_game; }

fs::path default_maps_folder() { return dist::maps_folder(game_folder()); }

const std::vector<ui::PartCheck>& install_checks() {
    PlayUi&        ui = state();
    const fs::path game = game_folder();
    if (ui.checks_stale || game != ui.checked_root) {
        ui.checks = game.empty() ? std::vector<ui::PartCheck>{} : ui::check_install(game);
        ui.checked_root = game;
        ui.checks_stale = false;
    }
    return ui.checks;
}

void refresh_install_checks() { state().checks_stale = true; }

Status move_scripts_to_shipped_name(Shell& s, const std::string& shipped) {
    if (shipped.empty() || s.session().export_map_name() == shipped) return {};
    return ui::gamemode::rename_map(s.controller, shipped);
}

std::string export_map_name(Shell& s) {
    keep_map_name_current(s, state());
    return map_name(state());
}

std::string_view export_map_name_view(Shell& s) {
    keep_map_name_current(s, state());
    return state().map_name.data();
}

const char* play_failure_fix(std::span<const ui::Issue> raised) {
    if (publish_mutant() == "no-plugin-fix") return nullptr;
    const bool plugin = std::ranges::any_of(raised, [](const ui::Issue& issue) { return issue.code == "PLAY.PLUGIN_NOT_LOADED"; });
    return plugin ? ui_text("play.fix_plugin_not_loaded") : nullptr;
}

std::string stock_replacement_notice(Shell& s, ui::JobKind kind, std::string_view map_name) {
    if (!s.session().is_open() || !kfclvl::is_valid_map_name(map_name) || autosave_mutant("stock-silent")) return {};
    Result<ui::ExportTarget> target = ui::export_target(s.session().settings(), map_name, [&s](std::string_view n) { return is_stock_name(s, n); });
    return target.has_value() ? ui::stock_replacement_message(target.value(), kind == ui::JobKind::Play) : std::string();
}

// For the targets the project names, whatever the Export window's last export left out.
void export_map(Shell& s) {
    PlayUi& ui = state();
    keep_map_name_current(s, ui);
    ui.export_only.reset();
    ui.refusal.clear();
    if (new_layout()) ui.unfinished_listed = true;
    start_export(s, ui);
}

// A crash or a killed editor can leave Play's test map and the test start in the game. They go out once, as soon as no
// game runs and no other editor is starting one; a Play started before that takes them out itself.
static void clean_up_after_last_run(Shell& s, PlayUi& ui) {
    if (ui.cleaned_up || job_running(ui) || dist::game_launch_forbidden()) return;
    const auto now = std::chrono::steady_clock::now();
    if (now < ui.next_clean_up) return;
    ui.next_clean_up = now + std::chrono::seconds(5);
    if (evr::game_is_running()) return;

    // In each game the map goes first: while it is there, our plugin has to be there too, which keeps it out of a normal start.
    Status       maps;
    evr::Problem left;
    for (const fs::path& bin : evr::left_over_test_starts({})) {
        const Status taken = dist::take_test_maps_out(dist::maps_folder(bin.parent_path().parent_path()));
        if (!taken.ok()) maps = taken;
        else if (evr::Problem kept = evr::end_test_start(bin, {}); !kept.ok()) left = std::move(kept);
    }
    if (maps.ok()) {
        const fs::path game = game_folder();
        left = evr::end_left_over_test_starts({});
        if (left.reason != evr::Reason::GameRunning && !game.empty()) maps = dist::take_test_maps_out(dist::maps_folder(game));
        if (left.reason == evr::Reason::Malformed && maps.ok() && !game.empty()) {
            if (evr::Problem kept = evr::mend_test_start(dist::game_exe(game).parent_path(), exe_dir() / evr::kTestStartDll, {}); !kept.ok()) left = std::move(kept);
            else left = evr::end_left_over_test_starts({});
        }
    }
    ui.cleaned_up = maps.ok() && left.ok();
    if (ui.cleaned_up || left.reason == evr::Reason::GameRunning || std::exchange(ui.clean_up_told, true)) return;
    if (left.reason == evr::Reason::NotAGameFolder)
        log(s, LogLevel::Warning, "The last Play's test may still be in the game: its folder can't be reached (" + left.subject + "). Connect that drive while EchoConstruct is open.");
    else if (!left.ok())
        log(s, LogLevel::Warning, "The last Play's settings are still in EVR-Runtime: " + ui::runtime_problem(left) + " EchoConstruct keeps trying.");
    if (!maps.ok())
        log(s, LogLevel::Warning, "The last Play's test map is still in the game: " + maps.diagnostics().front().message + " EchoConstruct keeps trying.");
}

void tick_play(Shell& s) {
    PlayUi& ui = state();
    load_settings(ui);
    clean_up_after_last_run(s, ui);
    build_hooks().start_play = start_play;
    build_hooks().start_export = open_export;
    tick(s, ui);
    draw_version_prompt(s, ui);
    keep_map_name_current(s, ui);
    if (ui.restart && !job_running(ui)) {
        ui.restart = false;
        start_play(s);
    }
}

void copy_start_command(Shell& s) {
    ImGui::SetClipboardText(dist::launch_command(export_map_name(s), rules_gametype(s)).c_str());
}

bool game_running() { return state().monitor->running(); }

bool has_game_log() {
    const auto& job = state().job;
    return job && job->kind() == ui::JobKind::Play && job->game_log().has_value();
}

void open_game_log(Shell&) {
    if (!has_game_log()) return;
    ShellExecuteW(nullptr, L"open", state().job->game_log()->c_str(), nullptr, nullptr, SW_SHOWNORMAL);
}

void restart_play(Shell& s) {
    state().restart = true;   // start_play closes a game whose job is over
    stop_job(s);
}

std::string job_waits_for(Shell& s) { return must_wait(s) ? waiting_for(s) : ""; }

void start_play(Shell& s) {
    PlayUi& ui = state();
    if (!s.session().is_open() || job_running(ui) || ui.waiting || ui.looking_for_tools) return;
    keep_map_name_current(s, ui);
    if (first_check_waits(s, ui, true, start_play)) return;
    ui.unfinished_listed = true;
    const Targets pc{};
    if (target_stopped(s, Target::Pc)) {
        const std::span<const ReadyLine> lines = ready_lines(s, pc);
        const auto why = std::ranges::find_if(lines, &ReadyLine::stops_it);
        if (why != lines.end()) message(s, why->text, why->fix_label, offer_script_tools);
        return;
    }
    const std::size_t left = things_left(s, pc);
    start_job(s, ui, ui::JobKind::Play, {});
    if (left > 0 && ui.refusal.empty()) {
        message(s, std::to_string(left) + (left == 1 ? " thing isn't finished in this map." : " things aren't finished in this map."), "See all",
                [](Shell& sh) { open_window(sh, "check_map"); });
    }
}

bool quest_export_waits(Shell& s, std::function<void(Shell&)> then) {
    if (ui::script_compiler_known()) return false;
    state().looking_for_tools = WaitingExport{.then = std::move(then), .map = s.session().generation()};
    return true;
}

// One question, only for a map with scripts that can't all go to Quest. False: no export now.
bool confirm_quest_scripts(Shell& s) {
    const ui::EditorSession&           session = s.session();
    const std::string                  map = agent::script_map_name(s.controller);
    const std::vector<ui::PcOnlyThing> things = ui::pc_only_things({session.document(), session.graphs().get(), &session.project_events(), session.mode_spec(), map});
    const bool                         needs_tools = quest::app_runs_map_scripts() && !ui::quest_ships_map_scripts();
    std::string                        question;
    if (needs_tools && std::ranges::any_of(things, [](const ui::PcOnlyThing& t) { return t.kind != ui::PcOnlyThing::Kind::Buttons; })) {
        question = "Your scripts need Google's Android tools to run on Quest.\n\nGet the tools, or export the Quest map without scripts?";
    } else if (const std::shared_ptr<const ui::MapCost> cost = ui::map_cost_meter().snapshot(); !needs_tools && cost != nullptr) {
        for (const quest::QuestPreflightLine& line : cost->quest_preflight)
            if (line.code == "QP.PC_ONLY_SCRIPT" && line.hint == quest::kMissingStepHint) question += line.message + "\n";
        if (!question.empty()) question += "\nExport the rest of the map?";
    }
    if (question.empty()) return true;
    switch (project_prompts().ask_quest_scripts(question, needs_tools)) {
        case QuestScriptsChoice::Without: return true;
        case QuestScriptsChoice::GetTools: script::request_android_tools_offer(); return false;
        case QuestScriptsChoice::Cancel: break;
    }
    return false;
}

bool start_export_to(Shell& s, Targets targets, fs::path* folder, const std::string& pc_name) {
    PlayUi& ui = state();
    if (job_running(ui) || ui.waiting || ui.looking_for_tools) return false;
    keep_map_name_current(s, ui);
    ui.unfinished_listed = true;
    ui.refusal.clear();
    const std::optional<fs::path> asked_folder = folder != nullptr ? std::optional(*folder) : std::nullopt;
    const auto again = [targets, asked_folder, pc_name](Shell& sh) {
        fs::path chosen = asked_folder.value_or(fs::path());
        (void)start_export_to(sh, targets, asked_folder ? &chosen : nullptr, pc_name);
    };
    if (first_check_waits(s, ui, false, again) || (targets.quest && quest_export_waits(s, again))) return true;
    if (targets.quest && !confirm_quest_scripts(s)) return false;
    if (!confirm_stock_replacement(s, ui, ui::JobKind::Export)) return false;
    refresh_probe_coverage(s);
    fs::path next_to_map;
    fs::path file = choose_export_file(s, ui, targets, folder != nullptr ? *folder : next_to_map, pc_name);
    if (file.empty()) return false;
    ui.export_only = targets;
    start_job(s, ui, ui::JobKind::Export, std::move(file));
    return job_running(ui) || ui.waiting.has_value();
}

void put_old_map_back() {
    if (PlayUi& ui = state(); ui.job && !job_running(ui)) ui.job->put_old_map_back();
}

JobView job_view(Shell& s) {
    PlayUi& ui = state();
    JobView view{.waiting = ui.waiting || ui.looking_for_tools, .running = job_running(ui), .refusal = ui.refusal};
    if (ui.looking_for_tools) {
        const auto waited = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - ui.looking_for_tools->since).count();
        view.doing = doing_first(*ui.looking_for_tools);
        if (waited > 0) view.doing += " (" + std::to_string(waited) + " s)";
        view.play = ui.looking_for_tools->play;
        return view;
    }
    if (view.waiting) {
        view.doing = std::string("Waiting for ") + (lighting_fit_running() || editor_bake_running(s) ? "the lighting to finish" : waiting_for(s));
        const auto waited = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - ui.waiting->since).count();
        if (waited > 0) view.doing += " (" + std::to_string(waited) + " s)";
        view.play = ui.waiting->kind == ui::JobKind::Play;
        return view;
    }
    if (!ui.job) return view;
    const ui::PlayJob& job = *ui.job;
    view.stage = job.stage();
    view.play = job.kind() == ui::JobKind::Play;
    view.over = ui.all_read;
    view.cancelling = job.cancelling();
    view.in_game = view.stage == ui::JobStage::Loading || view.stage == ui::JobStage::InGame;
    view.can_skip_lighting = view.running && job.can_play_without_bake();
    switch (view.stage) {
        case ui::JobStage::BakingPreview:
        case ui::JobStage::BakingFinal: view.doing = "Finishing the lighting"; break;
        case ui::JobStage::Exporting: {
            const ui::PlayJob::Step step = job.step();
            view.doing = step.text.empty() ? "Making the map file" : step.text;
            view.share = step.share;
            break;
        }
        case ui::JobStage::Installing: view.doing = "Copying the map into the game"; break;
        case ui::JobStage::Launching: view.doing = "Starting Echo VR"; break;
        case ui::JobStage::Loading: view.doing = "Loading the map"; break;
        case ui::JobStage::InGame: view.doing = "In the game"; break;
        case ui::JobStage::Finished: view.doing = "Done"; break;
        case ui::JobStage::Failed: view.doing = "Stopped"; break;
        case ui::JobStage::Cancelled: view.doing = "Cancelled"; break;
    }
    if (view.cancelling && view.running) view.doing = "Cancelling";
    if (const std::string who = job.gpu_wait(); view.running && !who.empty()) view.doing = "Waiting: " + who + " is using the graphics card";
    view.server = ui.server_file;
    if (!view.over) return view;
    view.targets = ui.job_targets;
    view.pc = ui.pc_result;
    view.quest = ui.quest_result;
    view.output = job.output();
    view.unchecked = job.unchecked().size();
    view.lighting_fallback = job.lighting_fallback();
    view.why = first_blocking(ui);
    view.game_note = job.game_note();
    view.not_in_game = job.kept_out_of_game();
    view.can_put_old_map_back = job.can_put_old_map_back();
    view.changed_since = ui.job_generation != s.session().generation() || ui.job_revision != s.controller.edit_revision()
                         || (ui.lighting_was_open && lighting_state(s).step == LightingStep::Done);
    return view;
}

void stop_job(Shell& s) {
    PlayUi& ui = state();
    if (ui.waiting || ui.looking_for_tools) {
        ui.waiting.reset();
        ui.looking_for_tools.reset();
        log(s, LogLevel::Info, "Stopped waiting; nothing was started.");
    } else if (job_running(ui)) {
        ui.job->cancel();
    }
}

void skip_lighting() {
    if (PlayUi& ui = state(); ui.job && ui.job->can_play_without_bake()) ui.job->play_without_bake();
}

void draw_maps_folder_setting() { draw_maps_folder(state()); }

std::size_t maps_folder_problems() {
    PlayUi& ui = state();
    if (!ui.maps_scan) rescan_maps_folder(ui);
    return ui.maps_scan->refused.size() + ui.maps_scan->shadowed.size();
}

void draw_map_details(Shell& s) {
    keep_map_name_current(s, state());
    draw_map_fields(s, state());
    draw_map_info(s, state());
}

std::span<const ui::SpawnChoice> play_spawns(Shell& s) {
    PlayUi& ui = state();
    if (ui.spawns_revision != s.controller.edit_revision() || ui.spawns_generation != s.session().generation()) {
        ui.spawns = ui::play_start_spawns(s.session().document());
        ui.spawns_revision = s.controller.edit_revision();
        ui.spawns_generation = s.session().generation();
    }
    return ui.spawns;
}

bool draw_play_buttons(Shell& s, float hidden_label_w) {
    install_publish_hooks(s);
    build_hooks().start_export = export_map;
    build_hooks().start_play = [](Shell& sh) {
        keep_map_name_current(sh, state());
        start_job(sh, state(), ui::JobKind::Play, {});
    };
    PlayUi& ui = state();
    load_settings(ui);
    tick(s, ui);
    draw_version_prompt(s, ui);
    keep_map_name_current(s, ui);

    const bool  open = s.session().is_open();
    const bool  running = job_running(ui);
    const ImGuiStyle& style = ImGui::GetStyle();
    const char* play_icon = running ? ICON_LC_CIRCLE_STOP : ICON_LC_PLAY;
    const char* play_label = running ? stop_label(ui) : "Play";
    std::string status = ui.job ? job_status(*ui.job) : std::string();
    const bool  plugin_failed = ui.job && ui.job->stage() == ui::JobStage::Failed && play_failure_fix(ui.reported) != nullptr;
    if (plugin_failed) status = ui_text("play.plugin_not_loaded_status");
    const float status_w = status.empty() ? 0.f : ImGui::CalcTextSize(status.c_str()).x + style.ItemSpacing.x * 2.f;

    // Right-aligned after whatever the toolbar drew last (the Bake button); when the labels no longer fit
    // between the two, the buttons drop to icons, and past that they start right after it, never over it.
    ImGui::SameLine();
    const float free_x = ImGui::GetCursorPosX();
    const float right_x = ImGui::GetWindowContentRegionMax().x;
    const auto row_width = [&](bool icons) {
        return status_w + button_width(ICON_LC_PACKAGE, "Export", icons) + style.ItemSpacing.x + button_width(ICON_LC_PLAY, "Play", icons);
    };
    const bool icons_only = right_x - row_width(false) < free_x;
    const bool labels_fit = free_x + hidden_label_w + row_width(false) <= right_x;
    ImGui::SetCursorPosX(std::max(free_x, right_x - row_width(icons_only)));
    if (!status.empty()) {
        const ui::JobStage stage = ui.job->stage();
        const ImU32 colour = stage == ui::JobStage::Failed ? tok::error : stage == ui::JobStage::Cancelled ? tok::warn : tok::text_dim;
        ImGui::AlignTextToFramePadding();
        ImGui::PushStyleColor(ImGuiCol_Text, colour);
        kit::TextUnformatted(kit::text(status.c_str()));
        ImGui::PopStyleColor();
        item_tooltip(plugin_failed ? "play.plugin_not_loaded_status" : "toolbar.play_status");
        if (plugin_failed && ImGui::IsItemClicked()) {
            ui.show_setup = true;
            show_panel("Play");
        }
        ImGui::SameLine(0.f, style.ItemSpacing.x * 2.f);
    }
    if (button(ICON_LC_PACKAGE, "Export", "toolbar.export", false, open && !running, icons_only, job_block_reason(open))) start_export(s, ui);
    probe_click_targets().toolbar_export = ClickRect{ImGui::GetItemRectMin(), ImGui::GetItemRectMax()};
    ImGui::SameLine();
    if (running) {
        const bool in_game = std::string_view(play_label) == "Stop";
        if (button(play_icon, play_label, in_game ? "play.stop" : "play.cancel", false, !ui.job->cancelling(), icons_only, "Cancelling")) {
            ui.job->cancel();
        }
        if (ui.job->can_play_without_bake()) {
            ImGui::SameLine();
            if (button(ICON_LC_PLAY, "Play without finishing the lighting", "play.without_bake", false, true, icons_only)) ui.job->play_without_bake();
        }
    } else if (button(ICON_LC_PLAY, "Play", "toolbar.play", true, open, icons_only, job_block_reason(open))) {
        start_job(s, ui, ui::JobKind::Play, {});
    }
    return labels_fit;
}

}  // namespace echo::shell
