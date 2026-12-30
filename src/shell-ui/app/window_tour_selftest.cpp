// --selftest-window-tour --level <stock level | blank:<key>> --shots <dir>: saves one picture of the new layout with each
// window and page open, with an object and a light selected, and with the Play menu open. It fails only when something
// doesn't open; whether it looks right is for a person to say.
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <span>
#include <string>
#include <thread>

#include <imgui_internal.h>

#include <ui/canvas_rows.hpp>
#include <ui/file_formats.hpp>
#include <ui/runtime_manager.hpp>
#include <ui/shell_layout.hpp>

#include "commands.hpp"
#include "file_editor_api.hpp"
#include "graph_page.hpp"
#include "material_editor.hpp"
#include "prefs_hooks.hpp"
#include "runtime_ui.hpp"
#include "selftest_registry.hpp"
#include "shell.hpp"
#include "theme.hpp"

namespace echo::shell {
namespace {

using namespace std::chrono_literals;

struct Stop {
    const char* name;
    const char* window;
    const char* page;
};
constexpr Stop kWindows[] = {
    {"maps_new", "maps", "new"},          {"maps_open", "maps", "open"},           {"export", "export", ""},
    {"check_map", "check_map", ""},       {"settings_game", "settings", "game"},
    {"settings_camera", "settings", "camera"}, {"settings_look", "settings", "look"}, {"settings_keys", "settings", "keys"}, {"settings_assistant", "settings", "assistant"},
    {"settings_advanced", "settings", "advanced"}, {"help_start", "help", "start"}, {"help_guide", "help", "guide"},
    {"help_log", "help", "log"},          {"help_about", "help", "about"},         {"import", "import", ""},
    {"import_sounds", "import", "sounds"}, {"versions", "versions", ""},            {"find_replace", "find_replace", ""},
    {"lighting_options", "lighting_options", ""}, {"headset", "headset", ""},
};
constexpr const char* kMenus[] = {"title.file", "view.camera", "view.options", "title.play_menu"};
constexpr const char* kLibrary[] = {"props", "gameplay", "screens", "scripts", "materials", "mine"};

int run_window_tour(Shell& s, const SelftestArgs& args) {
    if (args.level.starts_with("blank:")) (void)create_new_map(s, args.level, "tour");
    else if (!s.session().is_open()) open_level(s, args.level.empty() ? "mpl_arena_a" : args.level);
    for (int i = 0; i < 6000 && !s.session().is_open() && args.frame(); ++i) std::this_thread::sleep_for(10ms);
    if (!s.session().is_open()) return std::printf("FAIL  %s did not open\n", args.level.c_str()), 1;

    int        failures = 0;
    const auto draw = [&](std::chrono::milliseconds time) {
        const auto until = std::chrono::steady_clock::now() + time;
        while (std::chrono::steady_clock::now() < until && args.frame()) std::this_thread::sleep_for(5ms);
    };
    const auto picture = [&](const std::string& name, bool open) {
        if (open) draw(1500ms);
        const bool saved = open && args.shot(args.shots / (name + ".png")) != nullptr;
        if (!saved) ++failures;
        std::printf("%s  %s\n", saved ? "PASS" : "FAIL", name.c_str());
        std::fflush(stdout);
    };
    std::error_code ignored;
    std::filesystem::create_directories(args.shots, ignored);
    if (const std::string percent(args.mutant("scale")); !percent.empty()) {
        ThemeOptions theme = interface_prefs().theme;
        theme.text_percent = static_cast<u16>(std::stoi(percent));
        set_theme_options(theme);
    }
    draw(25s);   // models, textures and light keep arriving after the map is open
    picture("map", true);

    for (const Stop& stop : kWindows) {
        open_window(s, stop.window, stop.page);
        draw(100ms);
        picture(stop.name, window_is_open(stop.window));
        close_window(s);
        draw(100ms);
    }
    for (const char* kind : kLibrary) {
        open_library(s, kind);
        picture(std::string("library_") + kind, true);
    }

    s.controller.clear_selection();
    for (const char* section : {"general", "game_mode", "teams", "sky", "sound", "players", "advanced"}) {
        open_map_section(s, section);
        picture(std::string("map_") + section, true);
    }
    for (const std::string menu : kMenus) {
        open_button_menu(menu);
        draw(300ms);
        picture("menu_" + menu.substr(menu.find('.') + 1), ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel));
        ImGui::ClosePopupsOverWindow(nullptr, false);
        draw(300ms);
    }

    const model::Document& doc = s.controller.document();
    const auto             screens = ui::canvas_rows(doc);
    const auto             light = s.controller.document().lights.begin();
    if (!doc.actors.empty()) {
        s.controller.select(std::span(&doc.actors[doc.actors.size() / 2].id, 1), ui::SelectMode::Replace);
        picture("object", true);
    }
    if (light != doc.lights.end()) s.controller.select_light(light->id, false);
    picture("light", light != doc.lights.end());
    s.controller.select(std::span<const ActorId>{}, ui::SelectMode::Replace);

    const auto page = [&](const std::string& name) {
        draw(3s);
        picture(name, !current_page().id.empty());
        show_map(s);
        draw(200ms);
    };
    if (!screens.rows.empty()) open_workspace(s, "screen", static_cast<u64>(static_cast<u32>(screens.rows.front().actor)));
    page("page_screen");
    open_events_page(s);
    page("page_script");
    const auto material = std::ranges::find(doc.resources, model::ResourceKind::Material, &model::Resource::kind);
    if (material != doc.resources.end()) {   // a game level has no material of its own
        open_material_editor(s, material->id);
        page("page_paint");
    }
    if (const std::vector<u64> files = ui::files::level_json_files(s.session()); !files.empty()) (void)open_in_file_editor(s, files.front());
    page("page_game_file");
    if (const evr::Installed runtime = ui::runtime_manager().now().installed; runtime.state == evr::State::OwnBuild) {
        ask_own_runtime(s, runtime.own_build, {});
        picture("own_runtime_question", question_is_open());   // last: nothing answers it
    }
    std::printf("window tour: %d did not open\n", failures);
    return failures == 0 ? 0 : 1;
}

const SelftestRegistration kWindowTour{"--selftest-window-tour", run_window_tour};

}  // namespace
}  // namespace echo::shell
