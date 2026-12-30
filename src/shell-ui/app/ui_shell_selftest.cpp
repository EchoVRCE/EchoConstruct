// --selftest-ui-shell [--level <map>] [--shots <folder>]: starts the new layout, prints what breaks its limits, opens a
// map and saves one picture of it as ui_shell.png. Then every window and page once: no Dear ImGui error and no shared id,
// and a picture of each for a person. Then the main window at three sizes and three text sizes: nothing covers anything else.
// --selftest-ui-shell-quick saves no pictures, for the release test. ECHO_D3D12_WARP=1 runs it without the graphics card.
#include <algorithm>
#include <cmath>
#include <iostream>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include <windows.h>

#include <imgui.h>
#include <imgui_internal.h>

#include <ui/canvas_rows.hpp>
#include <ui/file_formats.hpp>
#include <ui/material_presets.hpp>
#include <ui/shell_layout.hpp>

#include "agent/arrange_batch.hpp"
#include "arrange_menu.hpp"
#include "commands.hpp"
#include "file_editor_api.hpp"
#include "graph_page.hpp"
#include "imgui_guard.hpp"
#include "material_editor.hpp"
#include "play_export.hpp"
#include "prefs_hooks.hpp"
#include "selftest_registry.hpp"
#include "shell.hpp"
#include "theme.hpp"
#include "tool_dock.hpp"
#include "ui_mode.hpp"

namespace echo::shell {
namespace {

constexpr int kSettleFrames = 90;   // the map's models and pictures arrive over the first frames

struct Stop {
    const char* window;
    const char* page;
};
constexpr Stop kWindows[] = {
    {"maps", "new"}, {"maps", "open"}, {"maps", "levels"}, {"export", ""}, {"export", "online"}, {"settings", "game"},
    {"settings", "camera"}, {"settings", "look"}, {"settings", "keys"}, {"settings", "assistant"}, {"settings", "advanced"}, {"help", "start"},
    {"help", "guide"}, {"help", "about"}, {"import", ""}, {"import", "sounds"}, {"versions", ""}, {"find_replace", ""},
    {"new_screen", ""},
};
constexpr const char* kTools[] = {"materials", "script", "screens", "sounds", "object_data", "map_settings",
                                  "lighting", "visibility", "check_map", "log", "history", "assistant"};
constexpr const char* kLibrary[] = {"props", "gameplay", "screens", "scripts", "materials", "mine"};
constexpr const char* kMapSections[] = {"general", "game_mode", "teams", "sky", "sound", "players", "advanced"};
constexpr int         kFramesEach = 4;
constexpr double      kMaterialsWait = 15;   // seconds

void draw(const SelftestArgs& args, int frames) {
    while (frames-- > 0 && args.frame()) {}
}

// `name` saves what is on screen; empty: only draws it.
void look(const SelftestArgs& args, const std::string& name, int frames = kFramesEach) {
    draw(args, frames);
    if (!name.empty() && !args.shots.empty()) (void)args.shot(args.shots / (name + ".png"));
}

void set_text_size(int percent) {
    InterfacePrefs prefs = interface_prefs();
    prefs.theme.text_percent = static_cast<u16>(percent);
    set_interface_prefs(prefs, false);
    set_theme_options(prefs.theme);
}

void set_window_size(int width, int height) {
    const HWND window = static_cast<HWND>(ImGui::GetMainViewport()->PlatformHandleRaw);
    RECT       whole{}, inside{};
    GetWindowRect(window, &whole);
    GetClientRect(window, &inside);
    SetWindowPos(window, nullptr, 0, 0, width + (whole.right - whole.left) - inside.right, height + (whole.bottom - whole.top) - inside.bottom,
                 SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOSENDCHANGING);   // wider than this screen if need be
}

void draw_windows(Shell& s, const SelftestArgs& args, bool keep) {
    for (const Stop& stop : kWindows) {
        open_window(s, stop.window, stop.page);
        look(args, keep ? std::string("window_") + stop.window + "_" + stop.page : "");
        close_window(s);
        close_tool(s, stop.window);
    }
    open_headset_window(s);   // looks for a headset only once one of its buttons is pressed
    look(args, keep ? "window_headset" : "");
    close_window(s);
}

void pick_middle_object(Shell& s) {
    const model::Document& doc = s.controller.document();
    if (!doc.actors.empty()) s.controller.select(std::span(&doc.actors[doc.actors.size() / 2].id, 1), ui::SelectMode::Replace);
}

// Objects that pressing Delete took away while one is picked and the window called `focus` has the keys. They are brought back.
std::size_t deleted_with_focus(Shell& s, const SelftestArgs& args, const char* focus) {
    pick_middle_object(s);
    const std::size_t before = s.controller.document().actors.size();
    ImGui::SetWindowFocus(focus);
    draw(args, 2);
    ImGui::GetIO().AddKeyEvent(ImGuiKey_Delete, true);
    draw(args, 2);
    ImGui::GetIO().AddKeyEvent(ImGuiKey_Delete, false);
    draw(args, 2);
    const std::size_t after = s.controller.document().actors.size();
    if (after != before) s.controller.undo();
    return before - after;
}

// Arrange as the first edit after a map opens, with no assistant connected: nothing has named the map's objects before.
// Two objects of different heights end up with their bottoms level, by what the map draws.
bool lines_up_first(Shell& s, const SelftestArgs& args) {
    std::vector<ActorId> tops;
    for (const model::Actor& a : s.controller.document().actors)
        if (!a.parent) tops.push_back(a.id);
    s.controller.select(tops, ui::SelectMode::Replace);
    const auto height = [](const agent::ArrangeItem& item) { return item.bounds.hi.y - item.bounds.lo.y; };
    agent::ArrangeTargets pair;
    for (agent::ArrangeItem& item : movable_targets(s, 2)) {
        if (height(item) < 0.5f || height(item) > 20.f) continue;
        if (!pair.empty() && (std::abs(height(item) - height(pair[0])) < 0.5f || std::abs(item.bounds.lo.y - pair[0].bounds.lo.y) < 0.5f)) continue;
        pair.push_back(std::move(item));
        if (pair.size() == 2) break;
    }
    bool level = false;
    if (run_arrange_batch(s, agent::line_up_batch(pair, 1, -1))) {
        std::vector<f32> bottoms;
        for (const agent::ArrangeItem& item : movable_targets(s, 2))
            if (std::ranges::find(pair, item.handle, &agent::ArrangeItem::handle) != pair.end()) bottoms.push_back(item.bounds.lo.y);
        level = bottoms.size() == 2 && std::abs(bottoms[0] - bottoms[1]) < 0.01f;
        s.controller.undo();
    }
    s.controller.clear_selection();
    draw(args, 3);
    return level;
}

void press_alt(const SelftestArgs& args, ImGuiKey key) {
    ImGuiIO& io = ImGui::GetIO();
    io.AddKeyEvent(ImGuiMod_Alt, true);
    io.AddKeyEvent(key, true);
    draw(args, 2);
    io.AddKeyEvent(key, false);
    io.AddKeyEvent(ImGuiMod_Alt, false);
    draw(args, 4);
}

template <class Check>
void press_alt_keys(Shell& s, const SelftestArgs& args, Check&& check) {
    constexpr std::pair<ImGuiKey, const char*> kKeys[] = {
        {ImGuiKey_2, "lighting"}, {ImGuiKey_3, "script"}, {ImGuiKey_4, "screens"}, {ImGuiKey_5, "map_settings"}};
    for (const auto& [key, id] : kKeys) {
        press_alt(args, key);
        check(tool_is_open(id), std::string("Alt and its number open ") + id);
    }
    press_alt(args, ImGuiKey_1);
    check(focused_tool().empty(), "Alt+1 goes back to the map");
    for (const auto& [key, id] : kKeys) close_tool(s, id);
    draw(args, 3);
}

// Each tool window alone, then a script page and Materials beside the map at once, then Delete with the Log in front.
template <class Check>
void draw_tools(Shell& s, const SelftestArgs& args, Check&& check) {
    check(lines_up_first(s, args), "Line up works as the first edit on a map");
    press_alt_keys(s, args, check);
    pick_middle_object(s);
    for (const char* id : kTools) {
        open_tool(s, id);
        look(args, std::string("tool_") + id, 20);
        const bool opened = tool_is_open(id);
        close_tool(s, id);
        draw(args, 3);
        check(opened && !tool_is_open(id), std::string("the window ") + id + " opens and closes");
    }
    if (s.controller.document().actors.empty()) return check(false, "no object on the map: the windows' keys were not tested");

    open_events_page(s);
    draw(args, 5);
    open_tool(s, "script");
    open_tool(s, "materials");
    look(args, "tools_script_and_materials", 40);
    check(tool_is_open("script") && tool_is_open("materials"), "a script page and Materials are open at the same time");
    ImGui::SetWindowFocus("###tool_script");
    draw(args, 3);
    check(focused_tool() == "script", "the keys go to the Script window");
    check(!current_page().id.empty(), "a script page is open in the Script window");
    check(deleted_with_focus(s, args, "###tool_script") == 0, "Delete in the Script window leaves the map's objects alone");
    check(deleted_with_focus(s, args, "###tool_materials") == 0, "Delete in Materials leaves the map's objects alone");
    close_tool(s, "script");
    close_tool(s, "materials");
    draw(args, 5);
    show_map(s);
    close_all_workspaces(s);

    open_tool(s, "log");
    draw(args, 5);
    check(deleted_with_focus(s, args, "###tool_log") == 0, "Delete in the Log leaves the map's objects alone");
    check(deleted_with_focus(s, args, "##layout") > 0, "Delete on the map still deletes");
    close_tool(s, "log");
    s.controller.clear_selection();
    draw(args, 3);
}

bool docked(const char* window) {
    const ImGuiWindow* at = ImGui::FindWindowByName(window);
    return at != nullptr && at->DockIsActive && ImGui::DockNodeGetRootNode(at->DockNode)->ID == tool_dock::kBody;
}

// Where windows stand is in the layout file and comes back from it; Reset layout gives the first screen again.
template <class Check>
void keep_and_reset_places(Shell& s, const SelftestArgs& args, Check&& check) {
    const auto first_screen = [] { return docked("###tool_scene") && docked("###tool_details") && docked("###tool_library") && !docked("###tool_log"); };
    reset_layout();
    draw(args, 5);
    check(first_screen(), "Scene, Details and the Library stand round the map");

    ImGui::SetWindowDock(ImGui::FindWindowByName("###tool_details"), 0, ImGuiCond_Always);
    close_tool(s, "scene");
    open_tool(s, "log");
    draw(args, 5);
    ImGui::SetWindowDock(ImGui::FindWindowByName("###tool_log"), ImGui::FindWindowByName("###tool_library")->DockId, ImGuiCond_Always);
    draw(args, 5);
    layout_shutting_down();   // or the file says that the editor crashed, and then no window opens
    const std::string file = ImGui::SaveIniSettingsToMemory();
    reset_layout();
    draw(args, 5);
    check(first_screen() && !tool_is_open("log"), "Reset layout gives the first screen again");

    ImGui::LoadIniSettingsFromMemory(file.c_str(), file.size());
    draw(args, 5);
    check(!docked("###tool_details") && tool_is_open("details") && !tool_is_open("scene") && docked("###tool_log"), "the layout file brings every place back");
    open_details(s);
    open_tool(s, "scene");
    draw(args, 5);
    check(docked("###tool_scene"), "Scene comes back where it stood");
    reset_layout();
    draw(args, 5);
}

// Every dropdown of the page in front.
void draw_dropdowns(const SelftestArgs& args, const std::string& keep) {
    for (const std::string_view id : dropdown_ids()) {
        open_dropdown(id);
        look(args, keep.empty() ? keep : keep + std::string(id));
        ImGui::ClosePopupsOverWindow(nullptr, false);
    }
    open_dropdown({});   // one of a side menu this page doesn't show
    draw(args, 1);
}

// The three panels: every kind in the Library, every section of Map settings, an object and a light.
void draw_panels(Shell& s, const SelftestArgs& args, const std::string& keep) {
    for (const char* kind : kLibrary) {
        open_library(s, kind);
        look(args, keep.empty() ? keep : keep + "library_" + kind);
    }
    for (const char* section : kMapSections) {
        open_map_section(s, section);
        look(args, keep.empty() ? keep : keep + "map_" + section);
    }
    const model::Document& doc = s.controller.document();
    if (!doc.actors.empty()) s.controller.select(std::span(&doc.actors[doc.actors.size() / 2].id, 1), ui::SelectMode::Replace);
    look(args, keep.empty() ? keep : keep + "object");
    if (!doc.lights.empty()) s.controller.select_light(doc.lights.front().id, false);
    look(args, keep.empty() ? keep : keep + "light");
    s.controller.clear_selection();
}

// One object of each kind, for the parts of Details only that kind has.
int draw_kinds(Shell& s, const SelftestArgs& args) {
    std::vector<ui::ActorKind> seen;
    const auto&                actors = s.session().document().actors;
    for (u32 i = 0; i < s.outline.size() && i < actors.size(); ++i) {
        if (std::ranges::find(seen, s.outline[i].kind) != seen.end()) continue;
        seen.push_back(s.outline[i].kind);
        s.controller.select(std::span<const ActorId>(&actors[i].id, 1), ui::SelectMode::Replace);
        draw(args, 2);
    }
    s.controller.clear_selection();
    return static_cast<int>(seen.size());
}

int draw_pages(Shell& s, const SelftestArgs& args) {
    int        shown = 0;
    const auto page = [&] {
        look(args, "page_" + std::to_string(shown), 30);
        draw_dropdowns(args, "menu_page_" + std::to_string(shown) + "_");
        shown += !current_page().id.empty();
        show_map(s);
    };
    const model::Document& doc = s.controller.document();
    if (const auto screens = ui::canvas_rows(doc); !screens.rows.empty()) {
        open_workspace(s, "screen", static_cast<u64>(static_cast<u32>(screens.rows.front().actor)));
        page();
    }
    open_events_page(s);
    page();
    auto material = ui::create_from_preset(s.controller, ui::material_presets().front(), "Check");
    for (const double start = ImGui::GetTime(); !material.has_value() && ImGui::GetTime() - start < kMaterialsWait;) {   // it reads the game's materials first
        draw(args, 5);
        material = ui::create_from_preset(s.controller, ui::material_presets().front(), "Check");
    }
    if (material.has_value()) {
        open_material_editor(s, material.value());   // in the Materials window
        look(args, "page_material", 30);
        shown += tool_is_open("materials");
        close_tool(s, "materials");
        draw(args, 3);
        s.controller.undo();
    } else {
        std::cout << "    no material to paint: " << (material.diagnostics().empty() ? "no reason" : material.diagnostics().front().message) << std::endl;
    }
    if (const std::vector<u64> files = ui::files::level_json_files(s.session()); !files.empty()) {
        (void)open_in_file_editor(s, files.front());
        page();
    }
    return shown;
}

int run_ui_shell_selftest(Shell& s, const SelftestArgs& args) {
    int        failures = 0;
    const auto check = [&failures](bool ok, const std::string& what) {
        std::cout << (ok ? "  PASS " : "  FAIL ") << what << std::endl;
        if (!ok) ++failures;
    };

    check(new_layout(), "the new layout is on");
    for (const std::string& problem : layout_problems()) check(false, problem);
    check(args.frame(), "a frame is drawn with no map open");

    if (!s.session().is_open()) open_level(s, args.level.empty() ? std::string("mpl_arena_a") : args.level);
    check(s.session().is_open(), "a map opens");
    bool drawn = true;
    for (int i = 0; i < kSettleFrames && drawn; ++i) drawn = args.frame();
    check(drawn, "the layout draws with a map open");
    check(s.viewport.visible, "the map's view is on screen");
    check(!window_is_open(), "no window opened by itself");

    if (!args.shots.empty()) {
        const std::filesystem::path picture = args.shots / "ui_shell.png";
        std::error_code             ignored;
        std::filesystem::create_directories(args.shots, ignored);
        check(args.shot(picture) != nullptr, "picture: " + echo::path_utf8(picture));
    }

    check(imgui_guard::can_watch_ids(), "built with ECHO_UI_TEST_HOOKS");
    imgui_guard::watch_ids(true);
    std::size_t seen = 0;
    const auto  faults = [&](const std::string& what) {
        const std::vector<std::string>& all = imgui_guard::faults();
        for (std::size_t i = seen; i < all.size(); ++i) std::cout << "    " << all[i] << std::endl;
        check(all.size() == seen, what + ": " + std::to_string(all.size() - seen) + " faults");
        seen = all.size();
    };
    draw_windows(s, args, true);
    draw_tools(s, args, check);
    keep_and_reset_places(s, args, check);
    draw_panels(s, args, "100_");
    draw_dropdowns(args, "menu_");
    const int kinds = draw_kinds(s, args), pages = draw_pages(s, args);
    faults("ImGui errors and shared ids, " + std::to_string(kinds) + " kinds of object, " + std::to_string(pages) + " pages");

    const int    text_before = interface_prefs().theme.text_percent;
    const ImVec2 size_before = ImGui::GetIO().DisplaySize;
    set_text_size(100);
    draw(args, kFramesEach);
    const float normal_text = ImGui::GetFontSize();
    constexpr std::pair<int, int> kSizes[] = {{1280, 720}, {1920, 1080}, {2560, 1440}};
    for (const auto [width, height] : kSizes) {
        set_window_size(width, height);
        for (const int percent : {100, 130, 150}) {
            set_text_size(percent);
            draw(args, kFramesEach);
            const std::string where = std::to_string(width) + "x" + std::to_string(height) + " at " + std::to_string(percent) + "%";
            check(ImGui::GetIO().DisplaySize.x == static_cast<float>(width), where + ": the window has that size");
            check(std::abs(ImGui::GetFontSize() - normal_text * static_cast<float>(percent) / 100.f) <= 1.f, where + ": the text has that size");
            imgui_guard::watch_places(where);
            draw_panels(s, args, "");
            if (width == 1280) draw_windows(s, args, false), draw_dropdowns(args, "");
            look(args, "map_" + std::to_string(width) + "_" + std::to_string(percent), 0);
            imgui_guard::watch_places("");
            faults(where + ", nothing covers anything else or is cut off");
        }
    }
    // The next check may run in this same start.
    imgui_guard::watch_ids(false);
    set_text_size(text_before);
    set_window_size(static_cast<int>(size_before.x), static_cast<int>(size_before.y));
    show_map(s);
    draw(args, 1);
    std::cout << "ui-shell: " << (failures == 0 ? "ok" : std::to_string(failures) + " problems") << std::endl;
    return failures == 0 ? 0 : 1;
}

int run_without_pictures(Shell& s, const SelftestArgs& args) {
    SelftestArgs plain = args;
    plain.shots.clear();
    return run_ui_shell_selftest(s, plain);
}

const SelftestRegistration kUiShellSelftest("--selftest-ui-shell", run_ui_shell_selftest);
const SelftestRegistration kUiShellQuick("--selftest-ui-shell-quick", run_without_pictures);

}  // namespace
}  // namespace echo::shell
