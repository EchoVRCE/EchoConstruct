// Where the old panels' and commands' jobs live in the new layout.
#include <algorithm>
#include <optional>
#include <string>
#include <utility>

#include <imgui.h>

#include <ui/shell_layout.hpp>
#include <ui/user_templates.hpp>
#include <ui/ux6_parts.hpp>

#include "commands.hpp"
#include "details_sections.hpp"
#include "file_editor_api.hpp"
#include "graph_page.hpp"
#include "graph_panel.hpp"
#include "new_layout.hpp"
#include "play_export.hpp"
#include "shell.hpp"
#include "ui_mode.hpp"
#include "versions.hpp"

namespace echo::shell {

void quick_look_at_lighting(Shell&);   // finish_lighting.cpp

namespace {

using Go = void (*)(Shell&);

struct Home {
    std::string_view panel;
    Go               go;
};

// The caller has already said which script: graph_panel_open_stock or graph_panel_show.
void open_shown_script(Shell& s) {
    if (const std::optional<u64> stock = graph_panel_stock()) open_workspace(s, "script", *stock);
    else if (!open_script_page(s, graph_panel_focus_target().first)) open_library(s, "scripts");
}

// Every old panel by its id, then the other old windows.
constexpr Home kHomes[] = {
    {"Viewport", show_map},
    {"Hierarchy", show_map},
    {"LightList", [](Shell& s) { open_tool(s, "lighting"); }},
    {"undo_history", [](Shell& s) { open_tool(s, "history"); }},
    {"Inspector", [](Shell& s) { open_tool(s, "object_data"); }},
    {"Material", [](Shell& s) { open_tool(s, "materials", "object"); }},
    {"Effect", [](Shell& s) { open_details(s, "effect"); }},
    {"Visibility", [](Shell& s) { open_tool(s, "visibility"); }},
    {"Faces", cut_faces},
    {"Content", [](Shell& s) { open_library(s, "props"); }},
    {"Library", [](Shell& s) { open_library(s, "props"); }},
    {"Assets", [](Shell& s) { open_library(s, "mine"); }},
    {"ProjectMaterials", [](Shell& s) { open_tool(s, "materials", "list"); }},
    {"graph", open_shown_script},
    {"GraphDetails", open_shown_script},
    {"node_library", open_shown_script},
    {"stock_scripts", [](Shell& s) { open_tool(s, "script"); }},
    {"screens", [](Shell& s) { open_tool(s, "screens"); }},
    {"Level", [](Shell& s) { open_tool(s, "map_settings", "general"); }},
    {"LevelRules", [](Shell& s) { open_tool(s, "map_settings", "general"); }},
    {"Gamemode", [](Shell& s) { open_tool(s, "map_settings", "game_mode"); }},
    {"Cosmetics", [](Shell& s) { open_tool(s, "map_settings", "players"); }},
    {"Lighting", [](Shell& s) { open_tool(s, "lighting"); }},
    {"Checks", [](Shell& s) { open_window(s, "check_map"); }},
    {"Issues", [](Shell& s) { open_window(s, "check_map"); }},
    {"Play", open_export},
    {"Settings", [](Shell& s) { open_window(s, "settings", "game"); }},
    {"Preferences", [](Shell& s) { open_window(s, "settings", "game"); }},
    {"GettingStarted", [](Shell& s) { open_window(s, "help", "start"); }},
    {"Guide", [](Shell& s) { open_window(s, "help", "guide"); }},
    {"Console", [](Shell& s) { open_tool(s, "log"); }},
    {"QuestReport", [](Shell& s) { open_window(s, "export"); }},
    {"event_xref", open_events_page},
    {"MaterialEditor", [](Shell& s) { open_tool(s, "materials", "settings"); }},
    {"FileEditor", [](Shell& s) { open_game_files(s); }},

    {"add_popup", [](Shell& s) { open_library(s, {}); }},
    {"first_run", [](Shell& s) { open_window(s, "settings", "game"); }},
    {"new_map", [](Shell& s) { open_window(s, "maps", "new"); }},
    {"project_sounds", [](Shell& s) { open_tool(s, "sounds"); }},
};

const Home* home_of(std::string_view panel) {
    const Home* found = std::ranges::find(kHomes, panel, &Home::panel);
    return found != std::end(kHomes) ? found : nullptr;
}

const Home* g_asked = nullptr;   // show_panel has no Shell, so the trip waits for the next frame

void ask_template_name(Shell& s) {
    ask(s, {.title = "Save as a template", .text = "New maps can start from it.", .yes = "Save", .name = s.session().map_name(),
            .refuse = [](Shell&, const std::string& name) { return name.empty() ? std::string("Type a name first.") : std::string(); },
            .on_yes = [](Shell& sh, const std::string& name) {
                const Status saved = ui::save_as_template(sh.controller, name);
                message(sh, saved.ok() ? "Saved. File, New map lists it." : saved.diagnostics().front().message);
            }});
}

}  // namespace

bool ask_new_home(std::string_view panel) {
    if (!new_layout()) return false;
    const Home* home = home_of(panel);
    if (home != nullptr) g_asked = home;
    return home != nullptr;
}

void follow_asked_home(Shell& s) {
    if (const Home* home = std::exchange(g_asked, nullptr)) home->go(s);
}

bool run_in_new_layout(Shell& s, Command id) {
    switch (id) {
        case Command::NewFromTemplate:     open_window(s, "maps", "new"); return true;
        case Command::OpenProject:         open_window(s, "maps", "open"); return true;
        case Command::Play:                start_play(s); return true;
        case Command::Export:              open_export(s); return true;
        case Command::Setup:
        case Command::OpenPreferences:     open_window(s, "settings", "game"); return true;
        case Command::Shortcuts:           open_window(s, "help", "start"); return true;
        case Command::UserGuide:           open_window(s, "help", "guide"); return true;
        case Command::About:               open_window(s, "help", "about"); return true;
        case Command::BakeLighting:        finish_lighting(s); return true;
        case Command::BakeLightingPreview: quick_look_at_lighting(s); return true;
        case Command::OpenAdd:             open_library(s, {}); return true;
        case Command::FaceMode:            cut_faces(s); return true;
        case Command::ResetLayout:         reset_layout(); return true;
        case Command::SaveVersion:         open_versions(s); return true;
        case Command::SaveAsTemplate:
            if (s.session().is_open()) ask_template_name(s);
            return true;
        case Command::PlacementOptions:    message(s, "Those settings are under Snap, on the bar."); return true;
        case Command::ModeBuild:
            show_map(s);
            ImGui::SetWindowFocus("##layout");
            return true;
        case Command::ModeLight:           open_tool(s, "lighting"); return true;
        case Command::ModeScript:          open_tool(s, "script"); return true;
        case Command::ModeScreens:         open_tool(s, "screens"); return true;
        case Command::ModeGamemode:        open_tool(s, "map_settings", "game_mode"); return true;
        case Command::ModePublish:         open_export(s); return true;
        default:                           return false;
    }
}

}  // namespace echo::shell
