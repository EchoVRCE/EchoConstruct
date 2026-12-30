// For whoever runs an Echo-RS server: makes the server files of the game's own levels, from his own copy of the game. Needs no map.
#include "play_export.hpp"

#include <windows.h>
#include <shellapi.h>

#include <algorithm>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <echo/distribution/play.hpp>
#include <lucide_icons.h>

#include "commands.hpp"
#include "kit_imgui.hpp"
#include "maps_window.hpp"
#include "panels.hpp"
#include "play_panel.hpp"
#include "shell.hpp"
#include "theme.hpp"
#include "ui_kit.hpp"
#include "wait_time.hpp"
#include <ui/server_levels.hpp>
#include <ui/shell_layout.hpp>

namespace echo::shell {
namespace {
namespace fs = std::filesystem;

constexpr const char* kWindow = "server_files";
constexpr const char* kStart = "2 Start.cmd";   // in the folder that "1 Set up" of the hosts' zip makes
constexpr const char* kMadeWith = "EchoConstruct " ECHO_VERSION;

struct ServerFilesUi {
    fs::path                           folder;
    std::string                        folder_problem;
    std::optional<ui::ServerLevels>    all;
    bool                               all_told{};
    std::vector<std::string>           levels;   // those a server can have a file for
    std::string                        level;    // the one picked under "Only one level"
    std::shared_ptr<ui::ServerFileJob> one;
    bool                               one_told{};
};
ServerFilesUi g_ui;

void note(const std::string& text) {
    ImGui::PushStyleColor(ImGuiCol_Text, tok::text_2);
    kit::TextWrapped(ui::shown_text(text));
    ImGui::PopStyleColor();
}

bool has_start(const fs::path& folder) {
    std::error_code ec;
    return fs::exists(folder / kStart, ec);
}

bool holds(const fs::path& root, fs::path folder) {
    if (root.empty()) return false;
    for (;; folder = folder.parent_path()) {
        std::error_code ec;
        if (fs::equivalent(root, folder, ec)) return true;
        if (folder == folder.parent_path()) return false;
    }
}

// Empty, or why nothing may be written there.
std::string not_there(Shell& s, const fs::path& folder) {
    if (holds(game_folder(), folder) || dist::inside_game_folder(folder)) return "That folder belongs to Echo VR. Pick your server's folder, or a new one.";
    if (holds(s.settings.corpus, folder)) return "That folder holds the editor's copy of the game. Pick your server's folder, or a new one.";
    return {};
}

void choose_folder(Shell& s) {
    fs::path folder = pick_folder(g_ui.folder);
    if (folder.empty()) return;
    if (folder.filename() == "maps" && has_start(folder.parent_path())) folder = folder.parent_path();
    g_ui.folder_problem = not_there(s, folder);
    if (g_ui.folder_problem.empty()) g_ui.folder = std::move(folder);
}

void make_all(Shell& s) {
    g_ui.all.emplace(s.session().corpus(), game_folder(), kMadeWith, g_ui.folder, s.session().names());
    g_ui.all_told = false;
}

void make_one(Shell& s, bool by_scripts) {
    fs::path folder = pick_folder(g_ui.folder);
    if (folder.empty()) return;
    if (const std::string problem = not_there(s, folder); !problem.empty()) return message(s, problem);
    std::optional<ui::ServerFileRequest> request = ui::stock_server_request(s.session().corpus(), g_ui.level, s.session().names(), by_scripts);
    if (!request) return message(s, "Game servers don't run this level.");
    request->made_with = kMadeWith;
    request->game = game_folder();
    // Both kinds have the same file name, and a server knows the file by it.
    folder /= g_ui.level + (by_scripts ? " - its own scripts" : " - the server's rules");
    std::error_code ec;
    fs::create_directories(folder, ec);
    if (ec) return message(s, "Windows didn't let the editor make a folder there. Pick another place.");
    g_ui.one = ui::start_server_file(std::move(*request), std::move(folder));
    g_ui.one_told = false;
}

bool making_all() { return g_ui.all && !g_ui.all->over(); }
bool making_one() { return g_ui.one && g_ui.one->file() == nullptr; }

void draw_stop(bool stopping, auto&& stop) {
    if (kit::Button("Stop", kit::Kind::Secondary, kit::Size::Md, nullptr, ui::shown_text(stopping ? "It is stopping." : nullptr))) stop();
}

void draw_all_result() {
    if (!g_ui.all) return;
    const ui::ServerLevels& all = *g_ui.all;
    ImGui::Spacing();
    if (all.cancelled()) return note("Stopped. Until you make all six again, the server runs the game's levels by its own rules.");
    for (const std::string& problem : all.problems()) note(problem);
    if (all.made() == 0) return;
    kit::TextWrapped(ui::shown_text("Done: " + std::to_string(all.made()) + " of " + std::to_string(all.total()) + " files are in " + path_utf8(all.folder() / "maps") + "."));
    const std::string list(ui::kStockMapsList);
    note(has_start(all.folder()) ? "Next: stop your server and start it again with 2 Start. It reads " + list + " by itself."
                                 : "Next: start your server with --maps and this maps folder, and with --stock-map and the text in " + list + ".");
    if (kit::Button("Show the files")) show_in_explorer(all.folder() / "maps", false);
}

void draw_all(Shell& s) {
    ImGui::AlignTextToFramePadding();
    kit::TextWrapped(ui::shown_text(g_ui.folder.empty() ? std::string("First choose your server's folder, the one with 2 Start in it.") : "Folder: " + path_utf8(g_ui.folder)));
    if (kit::Button(kit::text(g_ui.folder.empty() ? "Choose the folder...###folder" : "Another folder...###folder"))) choose_folder(s);
    ImGui::SameLine();
    const char* const why_not = g_ui.folder.empty() ? "Choose the folder first." : nullptr;
    if (kit::Button("Make all six", kit::Kind::Primary, kit::Size::Md, nullptr, ui::shown_text(why_not))) make_all(s);
    if (!g_ui.folder_problem.empty()) note(g_ui.folder_problem);
    draw_all_result();
}

void draw_one(Shell& s) {
    if (!begin_section("server_files.one", "Only one level")) return;
    ImGui::SetNextItemWidth(px(320));
    if (kit::BeginCombo(kit::label("##level"), kit::opt_text(level_display_name(g_ui.level).c_str()))) {
        for (const std::string& level : g_ui.levels)
            if (kit::Selectable(kit::label((level_display_name(level) + "###" + level).c_str()), level == g_ui.level)) g_ui.level = level;
        ImGui::EndCombo();
    }
    if (kit::Button("The server's rules run the match...", kit::Kind::Secondary, kit::Size::Sm)) make_one(s, false);
    if (kit::Button("The level's own scripts run the match...", kit::Kind::Secondary, kit::Size::Sm)) make_one(s, true);
    note("Makes one file in a folder of its own. Your server uses it only when you allow it with --stock-map; the hosts' page says how.");
    if (g_ui.one) {
        const ui::ServerFile& file = *g_ui.one->file();
        if (!file.path.empty()) {
            note("Saved " + path_utf8(file.path) + ".");
            for (const ui::ServerFileNote& about : file.notes) note(about.text);
            if (!file.game_notes.empty() && kit::Button("Show the log", kit::Kind::Tertiary, kit::Size::Sm)) open_tool(s, "log");
            if (kit::Button("Show the file", kit::Kind::Secondary, kit::Size::Sm)) show_in_explorer(file.path, true);
        } else {
            note(g_ui.one->cancelled() ? std::string("Stopped. There is no file.") : "The file could not be made. " + file.why);
        }
    }
    end_section();
}

void draw_body(Shell& s) {
    if (making_all()) {
        ui::ServerLevels& all = *g_ui.all;
        draw_wait(ui::shown_text("Making the file of " + level_display_name(all.now()) + ". " + std::to_string(all.made()) + " of " + std::to_string(all.total()) + " are done"),
                  {.share = static_cast<float>(all.made()) / static_cast<float>(all.total())});
        note("All six can take a quarter of an hour the first time. You can close this window and go on working; the editor tells you when they are ready.");
        return draw_stop(all.cancelled(), [&] { all.cancel(); });
    }
    if (making_one()) {
        draw_wait("The file for your server is being made. The first one of a level can take some minutes", {});
        return draw_stop(g_ui.one->cancelled(), [] { g_ui.one->cancel(); });
    }
    note("With these files, an Echo-RS server runs the game's six levels by the levels' own scripts: the lobby, the Arena, Dyson, Combustion, Fission and Gauss. "
         "The editor makes them from your own copy of the game and changes nothing in it. You don't need to open a map.");
    note("They hold scripts of the game. Use them on your own server and don't pass them on.");
    ImGui::Spacing();
    if (game_copy_running()) return note("The editor is still copying the game's files. File, New map shows how far it is. Come back when it is done.");
    if (g_ui.levels.empty()) {
        note("The editor needs its copy of the game's files first.");
        if (kit::Button("Set up the game folder", kit::Kind::Primary)) run_command(s, Command::Setup);
        return;
    }
    draw_all(s);
    draw_one(s);
}

const WindowRegistration kServerFiles({.id = kWindow, .title = "The game's level files for my server", .size = {600, 0}, .body = draw_body});

}  // namespace

bool from_game_level(const Shell& s) {
    const ui::EditorSession& session = s.controller.session();
    return session.is_open() && session.is_stock_name(session.settings().level_name);
}

void open_server_files(Shell& s) {
    g_ui.levels.clear();
    for (const ui::StockLevelEntry& level : s.levels)
        if (ui::stock_server_request(s.session().corpus(), level.stem, s.session().names(), false)) g_ui.levels.push_back(level.stem);
    const auto offered = [](const std::string& level) { return std::ranges::find(g_ui.levels, level) != g_ui.levels.end(); };
    if (from_game_level(s) && offered(s.session().settings().level_name)) g_ui.level = s.session().settings().level_name;
    else if (!offered(g_ui.level)) g_ui.level = offered("mpl_arena_a") ? "mpl_arena_a" : g_ui.levels.empty() ? std::string() : g_ui.levels.front();
    open_window(s, kWindow);
}

void tick_server_files(Shell& s) {
    const auto tell = [&](bool& told, bool stopped, bool good, const char* ready, const char* failed) {
        if (std::exchange(told, true) || stopped || window_is_open(kWindow)) return;
        message(s, good ? ready : failed, "Show it", open_server_files);
    };
    if (g_ui.all && g_ui.all->step())
        tell(g_ui.all_told, g_ui.all->cancelled(), g_ui.all->problems().empty(), "The files for your server are ready.", "Not all files for your server could be made.");
    if (g_ui.one && g_ui.one->file() != nullptr) {
        if (!g_ui.one_told)
            for (const std::string& line : g_ui.one->file()->game_notes) log(s, LogLevel::Info, "On a game server: " + line);
        tell(g_ui.one_told, g_ui.one->cancelled(), !g_ui.one->file()->path.empty(), "The file for your server is ready.", "The file for your server could not be made.");
    }
}

}  // namespace echo::shell
