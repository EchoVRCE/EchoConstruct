// "Put on headset": exports the open map for Quest, puts it on the connected headset, and takes it off again.
// The headset work is quest::headset_link, off the main thread; this window asks, starts it and shows how it went.
#include <windows.h>
#include <shellapi.h>

#include <algorithm>
#include <atomic>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <echo/distribution/play.hpp>
#include <echo/foundation/app_data.hpp>
#include <echo/quest/headset_link.hpp>
#include <echo/scripting/toolchain_install.hpp>
#include <ui/app_jobs.hpp>
#include <ui/assistant_ask.hpp>
#include <ui/quest_library.hpp>
#include <ui/quest_pc_only.hpp>
#include <ui/quest_script_promote.hpp>
#include <ui/share_info.hpp>

#include "bake_ui.hpp"
#include "command_hooks.hpp"
#include "commands.hpp"
#include "kit_imgui.hpp"
#include "lucide_icons.h"
#include "panels.hpp"
#include "play_export.hpp"
#include "play_panel.hpp"
#include "ready_lines.hpp"
#include "shell.hpp"
#include "ui_kit.hpp"
#include "ui_mode.hpp"
#include <ui/shell_layout.hpp>

namespace echo::shell {

void draw_headset_window();
void stop_headset_job();

namespace {

namespace fs = std::filesystem;

constexpr std::string_view kQuestSuffix = "_lowspec";
constexpr const char*      kLobbyOnlyHere = "Only this headset shows it: other players always get the game's own social lobby.";

// The worker runs detached and shares its job with the window, so closing the editor never waits on it for long.
struct HeadsetJob {
    quest::HeadsetProgress  progress;
    script::InstallProgress download;
    std::atomic<bool>       running{true};
    Status                  status;     // these two are read only once `running` is false
    fs::path                game_data;  // a new copy of the headset's game data; empty: the one in use matches
};

enum class Stage { Idle, GettingAdb, GettingData, DataForInstall, Exporting, Installing, Restoring, SavingLog };

// The project's own export settings, put back once the headset export has read them.
struct ExportSettings {
    u64                         document{};
    persist::ExportTargets      targets;
    persist::QuestExportSettings quest;
};

struct HeadsetUi {
    Shell*                        shell{};
    bool                          open{};
    Stage                         stage{Stage::Idle};
    std::shared_ptr<HeadsetJob>   job;
    fs::path                      adb;
    bool                          terms_accepted{};
    std::optional<std::string>    level;   // the Quest level the map takes the place of; nullopt: its own
    u64                           level_for{~u64{}};   // the document the level was chosen for
    std::optional<ExportSettings> kept;
    fs::path                      copied_data;   // copied from the headset, but not opened yet: the next try uses it
    bool                          export_ran{};
    bool                          files_came{};   // the Quest files just arrived: Export can go on
    bool                          needs_runtime{};   // the headset has no EVR-Runtime: offer its page
    std::string                   combat_note;   // why a combat map being put on has no Echo Combat; said when it is on
    std::string                   message;
    kit::Tone                     tone{kit::Tone::Info};
};

HeadsetUi& state() {
    static HeadsetUi ui;
    return ui;
}

void say(HeadsetUi& ui, kit::Tone tone, std::string message) {
    ui.stage = Stage::Idle;
    ui.tone = tone;
    ui.message = std::move(message);
}

using Work = std::function<Status(quest::Adb&, HeadsetJob&)>;

void start_worker(HeadsetUi& ui, Stage stage, Work work) {
    ui.stage = stage;
    ui.message.clear();
    ui.files_came = ui.needs_runtime = false;
    ui.job = std::make_shared<HeadsetJob>();
    ui::app_detach([job = ui.job, adb = ui.adb, work = std::move(work)] {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
        try {
            job->status = dist::test_copy() ? Status({Diagnostic{Severity::Blocking, "TEST_COPY", dist::kTestCopyRefusal, {}, {}}})
                                            : work(*quest::make_adb(adb, &job->progress.cancel), *job);
        } catch (const std::exception& error) {
            job->status = Status({Diagnostic{Severity::Blocking, "QUEST.HEADSET.FAILED", std::string("It stopped on an unexpected error: ") + error.what(), {}, {}}});
        }
        job->running = false;
    });
}

Status refused(const std::vector<Diagnostic>& why) { return Status(why); }

void start_restoring(HeadsetUi& ui) {
    start_worker(ui, Stage::Restoring, [](quest::Adb& adb, HeadsetJob& job) { return quest::take_off_headset(adb, quest::headset_copies_folder(), job.progress); });
}

fs::path log_file() { return app_data_root() / "headset-log" / "evr-runtime.txt"; }

void start_saving_log(HeadsetUi& ui) {
    start_worker(ui, Stage::SavingLog, [](quest::Adb& adb, HeadsetJob& job) { return quest::save_headset_log(adb, log_file(), job.progress); });
}

void open_link(std::string_view url) { ShellExecuteW(nullptr, L"open", std::wstring(url.begin(), url.end()).c_str(), nullptr, nullptr, SW_SHOWNORMAL); }

void start_getting_data(HeadsetUi& ui, Stage stage) {
    // Only a combat map needs Echo Combat, so only then is it said that the headset has none.
    const bool combat = combat_map_open(*ui.shell);
    start_worker(ui, stage, [stage, combat, in_use = ui.shell->settings.quest_packages, unopened = ui.copied_data](quest::Adb& adb, HeadsetJob& job) -> Status {
        const fs::path copies = app_data_root() / "quest-data";
        job.progress.say("Checking the headset");
        const Result<bool> same = quest::game_data_matches(adb, unopened.empty() ? in_use : unopened);
        if (!same.has_value()) return refused({same.diagnostics().begin(), same.diagnostics().end()});
        job.game_data = unopened;
        std::vector<Diagnostic> combat_notes;
        if (same.value()) {
            // Echo Combat can be newer than the game data here. Putting any other map on doesn't wait for it.
            if (combat || stage == Stage::GettingData) combat_notes = quest::copy_combat_pack(adb, copies, job.progress);
        } else {
            const Result<fs::path> copied = quest::copy_game_data(adb, copies, job.progress);
            if (!copied.has_value()) return refused({copied.diagnostics().begin(), copied.diagnostics().end()});
            job.game_data = copied.value();
            combat_notes.assign(copied.diagnostics().begin(), copied.diagnostics().end());
        }
        return combat ? Status(std::move(combat_notes)) : Status();
    });
}

bool use_game_data(HeadsetUi& ui, const fs::path& copied) {
    Shell&            s = *ui.shell;
    ui::QuestLibrary& library = s.controller.quest_library();
    if (!copied.empty()) {
        ui.copied_data = copied;
        if (const Status opened = library.set_source(copied, s.settings.corpus); !opened.ok()) {
            say(ui, kit::Tone::Error, opened.diagnostics().front().message);
            return false;
        }
        ui.copied_data.clear();
        s.settings.quest_packages = library.packages();
        save_settings(s);
    }
    return true;
}

// Why the map cannot be exported now; nullptr when it can.
const char* export_block_reason(Shell& s) {
    if (!s.session().is_open()) return "Open a map first.";
    if (s.settings.corpus.empty()) return "Finish the game setup in Settings first.";
    if (play_job_busy() || job_view(s).waiting) return "A Play or Export is already running.";
    if (lighting_fit_running() || (s.bake && s.bake->status().badge == ui::LightingBadge::Baking) || s.session().layer_load_in_flight())
        return "Wait for the level and its lighting to finish.";
    return nullptr;
}

fs::path export_folder() { return app_data_root() / "headset-export"; }

void restore_export_settings(HeadsetUi& ui) {
    if (!ui.kept) return;
    Shell& s = *ui.shell;
    if (s.controller.document_generation() == ui.kept->document) {
        s.session().set_export_targets(ui.kept->targets);
        ui.kept->quest.headset_level = ui.level;
        s.session().set_quest_export(ui.kept->quest);
    }
    ui.kept.reset();
}

void start_exporting(HeadsetUi& ui) {
    Shell& s = *ui.shell;
    if (const char* reason = export_block_reason(s)) return say(ui, kit::Tone::Error, reason);
    if (const std::string& why = cannot_replace_on_headset(s); ui.level && !why.empty()) return say(ui, kit::Tone::Error, why);
    if (quest_export_waits(s, [](Shell&) { start_exporting(state()); })) return say(ui, kit::Tone::Info, "Looking for the script tools on this PC. The map is sent after that.");
    if (!confirm_quest_scripts(s)) return say(ui, kit::Tone::Info, "Nothing was sent to the headset.");
    std::error_code ec;
    fs::remove_all(export_folder(), ec);
    fs::create_directories(export_folder(), ec);
    const std::string map = export_map_name(s);

    ui.kept = ExportSettings{s.controller.document_generation(), s.session().export_targets(), s.session().quest_export()};
    persist::QuestExportSettings quest = ui.kept->quest;
    quest.headset_test_pack = true;
    quest.headset_level = ui.level;
    s.session().set_export_targets({false, true});
    s.session().set_quest_export(std::move(quest));

    // This window has already asked where the map goes and what it replaces.
    ProjectPrompts& prompts = project_prompts();
    const auto      ask = prompts.ask_replace_stock;
    const auto      choose = prompts.choose_export_file;
    prompts.ask_replace_stock = [](const std::string&, bool) { return StockChoice::Replace; };
    prompts.choose_export_file = [&](const std::string&) { return export_folder() / path_from_utf8(map + ".kfclvl"); };
    ui.stage = Stage::Exporting;
    ui.message.clear();
    export_map(s);
    ui.export_ran = play_job_busy();
    prompts.ask_replace_stock = ask;
    prompts.choose_export_file = choose;
}

void poll_export(HeadsetUi& ui) {
    if (play_job_busy()) {
        ui.export_ran = true;
        return;
    }
    if (!ui.export_ran) {   // refused, or held by a check, which the window says
        const std::string why = job_view(*ui.shell).refusal;
        if (why.empty()) return;
        restore_export_settings(ui);
        return say(ui, kit::Tone::Error, "The map was not exported, so nothing was sent to the headset. " + why);
    }
    const std::optional<ui::ExportOutcome> outcome = last_export_outcome();
    if (!outcome) return;
    restore_export_settings(ui);
    const fs::path pack = ui::headset_pack(*outcome, export_folder());
    if (pack.empty())
        return say(ui, kit::Tone::Error, "The map was not exported, so nothing was sent to the headset. " +
                                             (outcome->quest.why.empty() ? std::string("Check map says why.") : outcome->quest.why));
    start_worker(ui, Stage::Installing, [pack](quest::Adb& adb, HeadsetJob& job) { return quest::put_on_headset(adb, pack, quest::headset_copies_folder(), job.progress); });
}

void finish_job(HeadsetUi& ui) {
    const std::shared_ptr<HeadsetJob> job = std::move(ui.job);
    const std::span<const Diagnostic> said = job->status.diagnostics();
    if (!job->status.ok()) {
        ui.needs_runtime = said.front().code == "QUEST.HEADSET.NO_RUNTIME";
        return say(ui, kit::Tone::Error, said.front().message);
    }
    std::error_code ec;
    switch (ui.stage) {
    case Stage::GettingAdb:
        ui.adb = quest::find_adb();
        say(ui, kit::Tone::Ok, "Google's platform tools are ready.");
        break;
    case Stage::GettingData:
        if (use_game_data(ui, job->game_data)) {
            say(ui, kit::Tone::Ok, std::string(job->game_data.empty() ? "The game data on this PC is already the headset's." : "The headset's game data is now on this PC.") +
                                       (said.empty() ? std::string() : " " + said.front().message));
            ui.files_came = true;
        }
        break;
    case Stage::DataForInstall:
        ui.combat_note = said.empty() ? std::string() : " " + said.front().message;
        if (use_game_data(ui, job->game_data)) start_exporting(ui);
        break;
    case Stage::Installing:
        fs::remove_all(export_folder(), ec);
        say(ui, kit::Tone::Ok, "Your map is on the headset. Start Echo VR there to play it. New posters and cosmetics wait until you take it off." +
                                   (said.empty() ? std::string() : " " + said.front().message) + ui.combat_note);
        break;
    case Stage::Restoring: say(ui, kit::Tone::Ok, "Your map is off. The headset has the original game again."); break;
    case Stage::SavingLog:
        say(ui, kit::Tone::Ok, "The log is saved. Its folder is open.");
        ShellExecuteW(nullptr, L"open", log_file().parent_path().c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        break;
    case Stage::Idle:
    case Stage::Exporting: break;
    }
}

// "Arena" for mpl_arena_a_lowspec.
std::string level_label(std::string_view quest_name) {
    if (quest_name.ends_with(kQuestSuffix)) quest_name.remove_suffix(kQuestSuffix.size());
    return level_display_name(quest_name);
}

// The shared global level is no session's level; a map in its place would break them all.
bool can_be_replaced(const ui::QuestLevel& level) {
    return !level.mode_family.empty() && !level.pc_parent.empty() && level.quest_name.ends_with(kQuestSuffix);
}

void draw_level_choice(HeadsetUi& ui) {
    if (const std::string& why = cannot_replace_on_headset(*ui.shell); !why.empty()) {
        ui.level.reset();
        return kit::TextWrapped(kit::format("%s", why.c_str()));
    }
    const std::string shown = ui.level ? level_label(*ui.level) : std::string("Its own level");
    ImGui::AlignTextToFramePadding();
    kit::TextUnformatted("Load on headset as");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(-1);
    if (kit::BeginCombo(kit::label("##load_on_headset_as"), kit::opt_text(shown.c_str()))) {
        for (const ui::QuestLevel& level : ui.shell->controller.quest_library().levels()) {
            if (!can_be_replaced(level)) continue;
            ImGui::PushID(level.quest_name.c_str());
            if (kit::Selectable(kit::label(level_label(level.quest_name).c_str()), ui.level == level.quest_name)) ui.level = level.quest_name;
            ImGui::PopID();
        }
        ImGui::Separator();
        if (kit::Selectable(kit::label("Its own level"), !ui.level)) ui.level.reset();
        ImGui::EndCombo();
    }
    kit::TextWrapped(ui.level ? kit::format("Your map takes the place of %s: start a match there on this headset and you are in your map. "
                                            "Take it off brings the old level back.", shown.c_str())
                              : kit::format("The game's own levels stay as they are. You can't start your map from the headset then: only a server that asks for %s loads it.",
                                            export_map_name(*ui.shell).c_str()));
    if (ui.level && ui::is_social_lobby(*ui.level)) kit::TextWrapped(kit::format("%s", kLobbyOnlyHere));
}

void draw_get_adb(HeadsetUi& ui) {
    const script::AndroidToolsPackage& package = script::kHeadsetTools;
    kit::TextWrapped(kit::format("Copying files to a headset needs adb, from Google's %s. EchoConstruct can download it from Google (%s) into its own folder.",
                                 std::string(package.name).c_str(), script::megabytes(package.download_bytes).c_str()));
    if (kit::Button("Read Google's terms", kit::Kind::Tertiary)) {
        open_link(package.licence_url);
    }
    kit::Toggle("I accept Google's terms for the platform tools", &ui.terms_accepted);
    if (kit::Button("Download from Google", kit::Kind::Primary, kit::Size::Md, nullptr, ui::shown_text(ui.terms_accepted ? nullptr : "Accept Google's terms first."))) {
        start_worker(ui, Stage::GettingAdb, [](quest::Adb&, HeadsetJob& job) { return quest::install_headset_tools(job.download); });
    }
    ImGui::SameLine();
    if (kit::Button("Use a copy I have...")) {
        if (const fs::path folder = pick_folder({}); !folder.empty()) {
            const Status saved = quest::save_chosen_adb(folder / "adb.exe");
            if (saved.ok()) ui.adb = quest::find_adb();
            else say(ui, kit::Tone::Error, saved.diagnostics().front().message);
        }
    }
}

void draw_progress(HeadsetUi& ui) {
    if (ui.stage == Stage::Exporting) {
        if (ui.export_ran) return kit::TextWrapped("Exporting your map for Quest. After that it goes on the headset by itself. Leave the cable connected.");
        kit::TextWrapped("The export has not started: something in the map has to be fixed first. Then come back and try again.");
        const bool look = kit::Button("Open Check map");
        ImGui::SameLine();
        if (look || kit::Button("Cancel")) {
            restore_export_settings(ui);
            say(ui, kit::Tone::Info, "Cancelled. Nothing was sent to the headset.");
        }
        if (look) open_window(*ui.shell, "check_map");
        return;
    }
    HeadsetJob& job = *ui.job;
    if (ui.stage == Stage::GettingAdb) {
        kit::TextWrapped("Downloading from Google...");
        if (job.download.download_size > 0) kit::ProgressBar(static_cast<float>(static_cast<double>(job.download.downloaded) / static_cast<double>(job.download.download_size)));
    } else {
        kit::TextWrapped(kit::format("%s", job.progress.said().c_str()));
        if (const int steps = job.progress.steps; steps > 0) kit::ProgressBar(static_cast<float>(job.progress.step) / static_cast<float>(steps));
    }
    if (job.progress.cancel) {
        kit::TextDisabled("Stopping...");
    } else if (kit::Button("Cancel")) {
        job.progress.cancel = true;
        job.download.cancel = true;
    }
}

void draw_actions(HeadsetUi& ui) {
    Shell&     s = *ui.shell;
    const bool files = quest_files_set(s);
    const char* const no_corpus = s.settings.corpus.empty() ? "Finish the game setup in Settings first." : nullptr;
    if (!files) {
        kit::SubHeading("First: get the Quest game's files");
        kit::TextWrapped("The editor needs them once. Quit Echo VR on the headset and connect it with a USB cable. Copying takes a while.");
        if (kit::Button("Get game data from headset", kit::Kind::Primary, kit::Size::Md, nullptr, ui::shown_text(no_corpus))) start_getting_data(ui, Stage::GettingData);
        ImGui::SameLine();
        if (kit::Button("I have the files already", kit::Kind::Tertiary)) open_window(s, "settings", "game");
        ImGui::Spacing();
        if (s.session().is_open()) kit::SubHeading("Then: put your map on the headset");
    }
    if (no_corpus) {
        kit::TextWrapped("The game setup on this PC has to be finished first.");
        if (kit::Button("Open Settings")) return open_window(s, "settings", "game");
    }
    if (s.session().is_open()) {
        if (combat_map_open(s)) kit::TextWrapped(kit::format("%s", ui::kCombatUnfinished));
        draw_level_choice(ui);
        ImGui::Spacing();
        if (kit::Button("Put on headset", files ? kit::Kind::Primary : kit::Kind::Secondary, kit::Size::Md, nullptr, ui::shown_text(export_block_reason(s))))
            start_getting_data(ui, Stage::DataForInstall);
        ImGui::SameLine();
    }
    if (!s.session().is_open()) kit::TextWrapped("Is a map of yours on the headset? Connect it and take the map off here.");
    if (kit::Button("Take it off")) start_restoring(ui);
    if (!files) return;
    ImGui::SameLine();
    if (kit::Button("Get game data from headset", kit::Kind::Tertiary, kit::Size::Md, nullptr, ui::shown_text(no_corpus))) start_getting_data(ui, Stage::GettingData);
    ImGui::SameLine();
    if (kit::Button("Save the log", kit::Kind::Tertiary)) start_saving_log(ui);
    item_tooltip("headset.save_log");
}

// The level matches of the map's own mode load. No headset level is known for combat until the Quest files are here.
std::optional<std::string> usual_level(Shell& s) {
    const std::string_view mode = s.controller.play_preset().key;
    if (std::optional<std::string> usual = ui::usual_headset_level(mode, s.session().settings().level_name)) return usual;
    for (const ui::QuestLevel& level : s.controller.quest_library().levels())
        if (can_be_replaced(level) && level.mode_family == mode) return level.quest_name;
    return std::nullopt;
}

void choose_usual_level(HeadsetUi& ui) {
    Shell& s = *ui.shell;
    if (ui.level_for == s.controller.document_generation()) return;
    ui.level_for = s.controller.document_generation();
    const persist::QuestExportSettings quest = s.session().quest_export();
    ui.level = quest.headset_level || quest.headset_test_pack ? quest.headset_level : usual_level(s);
}

void ready_headset(Shell& s) {
    HeadsetUi& ui = state();
    if (ui.stage != Stage::Idle) return;
    ui.shell = &s;
    ui.adb = quest::find_adb();
    ui.message.clear();
    ui.files_came = ui.needs_runtime = false;
    ui::QuestLibrary& library = s.controller.quest_library();
    if (!library.source() && !s.settings.quest_packages.empty()) (void)library.set_source(s.settings.quest_packages, s.settings.corpus);
    choose_usual_level(ui);
}

Status cannot_start(std::string why) { return Status({Diagnostic{Severity::Blocking, "QUEST.HEADSET.NOT_READY", std::move(why), {}, {}}}); }

// What the window's buttons do, once the user allowed the assistant's request.
Status start_for_assistant(Shell& s, ui::HeadsetAction action, std::optional<std::string> level) {
    ready_headset(s);
    HeadsetUi& ui = state();
    if (ui.stage != Stage::Idle) return cannot_start("The Quest headset window is still working.");
    if (ui.adb.empty()) return cannot_start("Open Settings > Game > Quest files, choose Get them from the headset, and download adb from Google first.");
    if (action == ui::HeadsetAction::Restore) {
        start_restoring(ui);
        return {};
    }
    if (s.settings.corpus.empty()) return cannot_start("Finish the game setup in Settings first.");
    if (action == ui::HeadsetAction::GetGameData) {
        start_getting_data(ui, Stage::GettingData);
        return {};
    }
    if (const char* reason = export_block_reason(s)) return cannot_start(reason);
    if (const std::string& why = cannot_replace_on_headset(s); level && !why.empty()) return cannot_start(why);
    if (level && !std::ranges::any_of(s.controller.quest_library().levels(), [&](const ui::QuestLevel& l) { return can_be_replaced(l) && l.quest_name == *level; }))
        return cannot_start("The headset's game has no level called " + level_label(*level) + " that a map can take the place of.");
    ui.level = std::move(level);
    start_getting_data(ui, Stage::DataForInstall);
    return {};
}

const bool kAssistantHooks = [] {
    ui::headset_hooks() = {
        .start = start_for_assistant,
        .map_mark = [](Shell& s) { return std::to_string(s.controller.document_generation()) + "." + std::to_string(s.controller.edit_revision()); },
        .now = [] { return ui::HeadsetNow{!quest::find_adb().empty(), state().stage != Stage::Idle, state().job ? state().job->progress.said() : state().message}; },
        .level_name = level_label};
    return true;
}();

bool run_headset(Shell& s) {
    if (new_layout()) {
        open_headset_window(s);
        return true;
    }
    ready_headset(s);
    state().open = true;
    return true;
}
// Read by the tests: id, menu, label, shortcut and parity are literals.
const ExtCommandRegistration kHeadsetCommand{{"quest.headset", "File", "Quest headset...", "", "op:quest.headset",
                                              run_headset, nullptr, nullptr}};

void draw_headset_body(Shell& s) {
    HeadsetUi& ui = state();
    ui.shell = &s;
    if (ui.stage == Stage::Idle) choose_usual_level(ui);
    if (ui.stage != Stage::Idle) draw_progress(ui);
    else if (ui.adb.empty()) draw_get_adb(ui);
    else draw_actions(ui);
    if (ui.message.empty()) return;
    kit::BeginBanner(ui.tone, ui::shown_text(ui.message.c_str()));
    kit::EndBanner();
    if (ui.needs_runtime && kit::Button("Get EVR-Runtime", kit::Kind::Primary)) open_link(quest::kRuntimePage);
    if (ui.files_came && new_layout() && ui.shell->session().is_open() && kit::Button("Go on to Export", kit::Kind::Primary)) open_export(*ui.shell);
}

// Found by its other names too: data/ui/search_words.tsv.
const SearchSource kSearch([](Shell&, std::vector<SearchRow>& out) {
    out.push_back({ICON_LC_HEADSET, "Quest headset", "Settings > Game", [](Shell& s, u64) { open_headset_window(s); }});
});

const WindowRegistration kHeadsetWindow({.id = "headset", .title = "Quest headset", .size = ImVec2(560, 0), .body = draw_headset_body});

}  // namespace

const std::string& cannot_replace_on_headset(Shell& s) {
    static std::string text, made_for;
    static u64         document = ~u64{}, publishes = ~u64{};
    const std::string  map = export_map_name(s);
    if (document == s.controller.document_generation() && publishes == s.controller.counters().publishes && made_for == map) return text;
    if (!ui::script_compiler_known()) return text;
    document = s.controller.document_generation();
    publishes = s.controller.counters().publishes;
    made_for = map;
    text.clear();
    if (!s.session().is_open()) return text;
    if (const std::size_t beside = ui::levels_beside_map(s.session().settings(), s.controller.document(), map).size(); beside > 0) {
        text = "This map is made of " + std::to_string(beside + 1) + " levels, ";
        text += ui::quest_ships_map_scripts()
                    ? "so it can't take the place of a game level on the headset. It goes there as its own level, and only a server that asks for "
                          + map + " loads it. Without a server, press Play to try it on this PC, or use a map made of one level."
                    : "and that needs Google's Android tools to run on Quest. Settings > Game gets them. Or use a map made of one level.";
    }
    return text;
}

void open_headset_window(Shell& s) {
    ready_headset(s);
    open_window(s, "headset");
}

void poll_headset_job() {
    HeadsetUi& ui = state();
    if (ui.stage == Stage::Exporting) poll_export(ui);
    else if (ui.job && !ui.job->running) finish_job(ui);
}

// Every frame, from the status bar: a running job goes on with the window closed.
void draw_headset_window() {
    poll_headset_job();
    HeadsetUi& ui = state();
    if (!ui.open) return;
    ImGui::SetNextWindowSize(ImVec2(px(560), 0.f), ImGuiCond_Appearing);
    if (kit::Begin(kit::label("Quest headset"), &ui.open, ImGuiWindowFlags_NoDocking | ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings)) {
        draw_headset_body(*ui.shell);
    }
    ImGui::End();
}

void stop_headset_job() {
    HeadsetUi& ui = state();
    if (ui.job) {
        ui.job->progress.cancel = true;
        ui.job->download.cancel = true;
        for (int waited = 0; ui.job->running && waited < 30; ++waited) Sleep(100);
    }
    ui.job.reset();
}

}  // namespace echo::shell
