// The Settings window: six pages and one search over all of them.
#include <algorithm>
#include <array>
#include <cctype>
#include <set>
#include <span>
#include <string>
#include <string_view>

#include <imgui.h>

#include <echo/distribution/play.hpp>
#include <echo/scripting/toolchain_install.hpp>

#include "commands.hpp"
#include "kit_imgui.hpp"
#include "lucide_icons.h"
#include "mouse_prefs.hpp"
#include "panels.hpp"
#include "play_export.hpp"
#include "play_panel.hpp"
#include "prefs_search.hpp"
#include "ready_lines.hpp"
#include "runtime_ui.hpp"
#include "theme.hpp"
#include "ui_kit.hpp"
#include "versions.hpp"
#include <ui/origin_rebuild.hpp>
#include <ui/play_job.hpp>
#include <ui/proof_census.hpp>
#include <ui/quest_library.hpp>
#include <ui/runtime_manager.hpp>
#include <ui/shell_layout.hpp>
#include <ui/view_fov.hpp>

namespace echo::shell {
namespace {
namespace fs = std::filesystem;

constexpr const char* kWindow = "settings";
constexpr const char* kRuntimeItem = "EVR-Runtime";

struct Page {
    const char* id;
    const char* title;
};
constexpr std::array<Page, 6> kPages{
    {{"game", "Game"}, {"camera", "Camera"}, {"look", "Look"}, {"keys", "Keys"}, {"assistant", "Assistant"}, {"advanced", "Advanced"}}};

void note(const std::string& text) {
    ImGui::PushStyleColor(ImGuiCol_Text, tok::text_2);
    kit::TextWrapped(kit::format("%s", text.c_str()));
    ImGui::PopStyleColor();
}

void row_label(const char* text) {
    ImGui::AlignTextToFramePadding();
    kit::TextUnformatted(kit::text(text));
    ImGui::SameLine(px(150));
}

enum class Setup : u8 { Ready, Optional, Missing };
std::set<std::string_view> g_open_items;   // whose details are shown

// One line: how it stands, its name, what it is set to and the button for its details. What is missing shows them always.
bool draw_item(const char* name, Setup state, const std::string& value, bool has_details = true) {
    const bool  open = has_details && (state == Setup::Missing || g_open_items.contains(name));
    const char* button = open ? "Hide" : state == Setup::Ready ? "Change..." : "Set up...";
    const float button_w = kit::ButtonWidth("Change...", kit::Kind::Tertiary, kit::Size::Sm);
    const float right = ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x;
    const float name_x = ImGui::GetCursorPosX() + px(26);
    const float value_x = name_x + px(154);
    ImGui::AlignTextToFramePadding();
    ImGui::PushStyleColor(ImGuiCol_Text, state == Setup::Ready ? tok::ok : state == Setup::Missing ? tok::warn : tok::text_faint);
    kit::TextUnformatted(kit::text(state == Setup::Ready ? ICON_LC_CIRCLE_CHECK : state == Setup::Missing ? ICON_LC_TRIANGLE_ALERT : ICON_LC_CIRCLE));
    ImGui::PopStyleColor();
    ImGui::SameLine();
    if (has_details && state != Setup::Missing) {
        ImGui::SetCursorPosX(right - button_w);
        if (kit::Button(ui::shown_text(button), kit::Kind::Tertiary, kit::Size::Sm)) {
            if (open) g_open_items.erase(name);
            else g_open_items.insert(name);
        }
        ImGui::SameLine();
    }
    ImGui::SetCursorPosX(name_x);
    ImGui::AlignTextToFramePadding();
    kit::TextUnformatted(kit::text(name));
    ImGui::SameLine();
    ImGui::SetCursorPosX(value_x);
    ImGui::PushTextWrapPos(right - button_w - px(12));
    ImGui::PushStyleColor(ImGuiCol_Text, tok::text_2);
    kit::TextUnformatted(ui::shown_text(value));
    ImGui::PopStyleColor();
    ImGui::PopTextWrapPos();
    if (open) ImGui::Indent(px(26));
    return open;
}

void end_item() { ImGui::Unindent(px(26)); }

void use_game_folder(Shell& s, const fs::path& folder) {
    const Result<fs::path> accepted = ui::accept_game_folder_setting(folder);
    if (!accepted.has_value()) return message(s, accepted.diagnostics().front().message);
    play_settings().game = accepted.value();
    detected_game_folder();
    refresh_install_checks();
    save_play_settings();
}

void draw_game_folder(Shell& s) {
    const fs::path game = game_folder();
    if (!draw_item("Game folder", game.empty() ? Setup::Missing : Setup::Ready, game.empty() ? "Echo VR was not found on this PC." : path_utf8(game))) return;
    if (kit::Button("Choose the game folder...")) {
        if (const fs::path picked = pick_folder(game); !picked.empty()) use_game_folder(s, picked);
    }
    if (!play_settings().game.empty()) {
        ImGui::SameLine();
        if (kit::Button("Find it for me")) use_game_folder(s, {});
    }
    end_item();
}

void draw_quest_files(Shell& s) {
    const fs::path& opened = s.controller.quest_library().packages();
    const fs::path  folder = opened.empty() ? s.settings.quest_packages : opened;
    const bool      set = quest_files_set(s);
    if (!draw_item("Quest files", set ? Setup::Ready : Setup::Optional, set ? path_utf8(folder) : "Not here. Only needed to make Quest maps.")) return;
    if (kit::Button("Get them from the headset...")) open_headset_window(s);
    ImGui::SameLine();
    if (kit::Button("Choose the folder...")) (void)choose_quest_files(s);
    note("The headset window also installs your map and puts the original game back.");
    end_item();
}

void draw_script_tools(Shell&) {
    const script::ToolchainReport* tools = toolchain_report();
    const bool  ready = tools != nullptr && tools->state == script::ToolchainState::Ready;
    const char* value = tools == nullptr ? "Looking for them..." : ready ? "Ready" : "Not installed. Only needed for scripts on Quest.";
    if (!draw_item("Script tools", ready ? Setup::Ready : Setup::Optional, value)) return;
    draw_toolchain_section();
    if (tools != nullptr && !ready) draw_toolchain_startup_option();
    end_item();
}

void draw_runtime(Shell& s) {
    const ui::RuntimeNow now = ui::runtime_manager().now();
    if (game_folder().empty() || now.installed.bin.empty())
        return (void)draw_item(kRuntimeItem, Setup::Optional, game_folder().empty() ? "Needs the game folder first." : "Looking at the game folder...", false);
    const Setup state = now.interrupted                           ? Setup::Missing
                        : now.installed.state == evr::State::Ready ? Setup::Ready
                        : now.installed.state == evr::State::None  ? Setup::Optional
                                                                   : Setup::Missing;
    if (!draw_item(kRuntimeItem, state, ui::runtime_line(now.installed))) return;
    draw_runtime_details(s);
    end_item();
}

void draw_maps(Shell&) {
    const fs::path    maps = default_maps_folder();
    const std::size_t refused = maps_folder_problems();
    const std::string value = maps.empty()   ? "Not there yet. Your first export makes it."
                              : refused == 0 ? path_utf8(maps)
                                             : std::to_string(refused) + (refused == 1 ? " file there doesn't" : " files there don't") + " load in the game.";
    if (!draw_item("Maps in the game", maps.empty() ? Setup::Optional : refused == 0 ? Setup::Ready : Setup::Missing, value, refused != 0)) return;
    draw_maps_folder_setting();
    end_item();
}

void draw_fov(Shell& s) {
    NumberEdit edit;
    const f32  fov = ui::viewport_fov_deg();
    if (slider_field(kit::label("Field of view"), fov, {.min = ui::kViewFovMinDeg, .max = ui::kViewFovMaxDeg, .unit = "deg", .decimals = 0}, edit))
        ui::set_viewport_fov_deg(static_cast<f32>(edit.on(fov)));
    if (field_state() == FieldState::Final) save_settings(s);
}

void change(const InterfacePrefs& prefs, bool save = true) {
    set_interface_prefs(prefs, save);
    set_theme_options(prefs.theme);
}

// The camera already uses the value while the slider moves; it is saved when it is let go.
void draw_speed(const ui::UserLabel& label, float MousePrefs::*value) {
    InterfacePrefs prefs = interface_prefs();
    NumberEdit     edit;
    if (!slider_field(label, prefs.mouse.*value, {.min = kMinMouseSpeed, .max = kMaxMouseSpeed, .unit = "x"}, edit)) return;
    prefs.mouse.*value = static_cast<float>(edit.on(prefs.mouse.*value));
    change(prefs, field_state() == FieldState::Final);
}

void draw_mouse(Shell&) {
    InterfacePrefs prefs = interface_prefs();
    if (switch_field(kit::label("Turn up and down the other way"), prefs.mouse.invert_y, prefs.mouse.invert_y)) change(prefs);
    draw_speed(kit::label("Orbit speed"), &MousePrefs::orbit_speed);
    draw_speed(kit::label("Fly speed"), &MousePrefs::fly_speed);
}

void draw_look(Shell&) {
    InterfacePrefs prefs = interface_prefs();
    row_label("Text size");
    if (kit::BeginSegmented("##text_size", kit::Size::Md)) {
        for (const u16 percent : kTextPercents) {
            const bool on = prefs.theme.text_percent == percent;
            if (!kit::SegmentButton(ui::shown_text(std::to_string(percent) + "%"), on) || on) continue;
            prefs.theme.text_percent = percent;
            change(prefs);
        }
        kit::EndSegmented();
    }
    bool safe_colours = prefs.theme.palette == Palette::ColourBlind;
    if (switch_field(kit::label("Colour-blind safe colours"), safe_colours, safe_colours)) {
        prefs.theme.palette = safe_colours ? Palette::ColourBlind : Palette::Standard;
        change(prefs);
    }
    if (switch_field(kit::label("High contrast"), prefs.theme.high_contrast, prefs.theme.high_contrast)) change(prefs);
}

bool launch_args_ok(const std::string& typed) {
    const Result<std::vector<std::string>> parsed = dist::parse_launch_arguments(typed);
    if (!parsed.has_value()) refuse_field(parsed.diagnostics().front().message);
    return parsed.has_value();
}

void draw_launch_args(Shell& s) {
    PlaySettings& settings = play_settings();
    std::string   everywhere = settings.launch_args;
    if (text_field(kit::label("Extra start options"), everywhere, "None") && launch_args_ok(everywhere)) {
        settings.launch_args = everywhere;
        save_play_settings();
    }
    item_tooltip("settings.launch_args");
    if (!s.session().is_open()) return;
    if (kit::Button("Copy the start command")) {
        copy_start_command(s);
        message(s, "Copied. Paste it in a command window to start Echo VR in this map.");
    }
    const std::optional<std::string> own = s.session().settings().play_launch_args;
    bool                             has_own = own.has_value();
    if (switch_field(kit::label("Other start options for this map"), has_own, has_own))
        s.session().set_play_launch_args(has_own ? std::optional<std::string>("") : std::nullopt);
    item_tooltip("settings.project_launch_args");
    std::string here = own.value_or("");
    if (own && text_field(kit::label("Start options of this map"), here, "None") && launch_args_ok(here)) s.session().set_play_launch_args(here);
}

void draw_version_check(Shell&) {
    PlaySettings& settings = play_settings();
    if (switch_field(kit::label("Ask before starting a game version that differs"), settings.check_game_version, settings.check_game_version))
        save_play_settings();
}

void draw_unlit_models(Shell&) {
    PlaySettings& settings = play_settings();
    if (switch_field(kit::label("Play my own models before they are lit"), settings.allow_unbaked_movables, settings.allow_unbaked_movables))
        save_play_settings();
    item_tooltip("ux5.unlit_models");
}

void draw_extract(Shell& s) {
    const bool copied = !needs_first_run(s);
    if (!draw_item("Unpacked game files", copied ? Setup::Ready : Setup::Missing, copied ? path_utf8(s.settings.corpus.parent_path()) : "Not on this PC yet. The editor reads the game from them.")) return;
    draw_preference_row(s, PrefRow::ExtractFolder);
    end_item();
}

void draw_repair_records(Shell& s) {
    const char* why_not = !s.session().is_open() ? "Open a map first." : s.controller.document().damaged_feature_origins.empty() ? "This map's notes aren't damaged." : nullptr;
    row_label("Notes on objects");
    if (kit::Button("Repair them", kit::Kind::Secondary, kit::Size::Md, nullptr, ui::shown_text(why_not))) {
        const Result<ui::OriginRebuildReport> repaired = ui::rebuild_origin_records(s.controller);
        message(s, repaired.has_value() ? repaired.value().text : repaired.diagnostics().front().message);
    }
    item_tooltip("ux5.repair_records");
}

void draw_ask_before_delete(Shell& s) {
    if (switch_field(kit::label("Ask before deleting"), s.settings.ask_before_delete, s.settings.ask_before_delete)) save_settings(s);
}

void draw_show_all(Shell&) {
    bool on = show_all_controls();
    if (switch_field(kit::label("Show all controls"), on, on)) set_show_all_controls(on);
    item_tooltip("tool.show_all");
}

void draw_extra_fields(Shell& s) { draw_preference_row(s, PrefRow::AdvancedEverywhere); }
void draw_keys(Shell& s) { draw_preference_row(s, PrefRow::Keys); }
void draw_connect(Shell& s) { draw_preference_row(s, PrefRow::AgentServer); }
void draw_skill(Shell& s) { draw_preference_row(s, PrefRow::ExportSkill); }

struct Setting {
    std::string_view page;
    const char*      name;
    std::string_view words;   // other words people search with
    void (*draw)(Shell&);
};
// In drawing order. A setting is in this table once, so it has one home.
constexpr Setting kSettings[] = {
    {"game", "Game folder", "echo vr install location path steam oculus", draw_game_folder},
    {"game", "Quest files", "headset apk obb package folder install restore", draw_quest_files},
    {"game", "Unpacked game files", "extract corpus disk space cache", draw_extract},
    {"game", "Maps in the game", "maps folder installed old refused", draw_maps},
    {"game", "Script tools", "compiler visual studio android ndk build tools install", draw_script_tools},
    {"game", kRuntimeItem, "nevr install repair remove play online friends loader setup", draw_runtime},
    {"camera", "Field of view", "fov zoom angle degrees", draw_fov},
    {"camera", "Mouse", "invert orbit fly speed sensitivity", draw_mouse},
    {"look", "Text size, colours and contrast", "font bigger smaller scale colour color blind accessibility theme", draw_look},
    {"keys", "Keyboard shortcuts", "keys hotkeys bindings rebind", draw_keys},
    {"assistant", "AI assistant", "claude mcp connect client agent activity", draw_connect},
    {"assistant", "Assistant skill files", "export claude docs", draw_skill},
    {"advanced", "Show all controls", "expert everything sections folds open counts", draw_show_all},
    {"advanced", "Recovery copy", "autosave crash backup minutes", draw_recovery_copy},
    {"advanced", "Extra start options", "launch arguments command line flags", draw_launch_args},
    {"advanced", "Game version check", "update mismatch build differs", draw_version_check},
    {"advanced", "Unlit models in Play", "movable unbaked import experimental lighting", draw_unlit_models},
    {"advanced", "Ask before deleting", "confirm delete remove question", draw_ask_before_delete},
    {"advanced", "Show every field", "expert details inspector", draw_extra_fields},
    {"advanced", "Repair the notes on objects", "rebuild origin records damaged refused fix", draw_repair_records},
};

std::array<char, 96> g_typed{};
std::string_view     g_scroll_to;   // the setting a search result asked for

char lower(char c) { return static_cast<char>(std::tolower(static_cast<unsigned char>(c))); }

bool contains(std::string_view text, std::string_view word) {
    return !std::ranges::search(text, word, {}, lower, lower).empty();
}

// Every word typed must be in the name or its other words.
bool matches(const Setting& setting, std::string_view query) {
    while (!query.empty()) {
        const std::size_t      space = query.find(' ');
        const std::string_view word = query.substr(0, space);
        if (!word.empty() && !contains(setting.name, word) && !contains(setting.words, word)) return false;
        query = space == std::string_view::npos ? std::string_view{} : query.substr(space + 1);
    }
    return true;
}

void draw_body(Shell& s) {
    const std::string_view query = g_typed.data();
    const std::string_view page = window_page().empty() ? std::string_view(kPages.front().id) : window_page();
    const float            height = std::min(px(520), ImGui::GetMainViewport()->WorkSize.y * 0.7f);
    ImGui::BeginChild("##pages", ImVec2(px(180), height));
    ImGui::SetNextItemWidth(-1);
    (void)kit::SearchField("##search", g_typed.data(), g_typed.size(), "Search settings");
    for (const Page& p : kPages) {
        if (!kit::NavItem(ui::shown_text(p.title), query.empty() && page == p.id)) continue;
        set_window_page(p.id);
        g_typed[0] = '\0';
    }
    ImGui::EndChild();
    ImGui::SameLine(0, px(16));
    ImGui::BeginChild("##settings", ImVec2(0, height));
    kit::ReserveScrollbar();
    bool any = false;
    for (const Setting& setting : kSettings) {
        if (query.empty() ? setting.page != page : !matches(setting, query)) continue;
        any = true;
        ImGui::PushID(setting.name);
        if (g_scroll_to == setting.name) {
            ImGui::SetScrollHereY(0);
            g_scroll_to = {};
        }
        setting.draw(s);
        ImGui::Spacing();
        ImGui::PopID();
    }
    if (!any) note("No setting has that name. Try another word.");
    ImGui::EndChild();
}

const WindowRegistration kSettingsWindow({.id = kWindow, .title = "Settings", .size = ImVec2(860, 0), .body = draw_body});

void open_setting(Shell& s, u64 index) {
    const Setting& setting = kSettings[index];
    g_typed[0] = '\0';
    g_scroll_to = setting.name;
    g_open_items.insert(setting.name);
    open_window(s, kWindow, setting.page);
}

void search_rows(Shell&, std::vector<SearchRow>& rows) {
    for (std::size_t i = 0; i < std::size(kSettings); ++i) {
        const auto page = std::ranges::find(kPages, kSettings[i].page, &Page::id);
        rows.push_back({ICON_LC_SETTINGS, kSettings[i].name, std::string("Settings > ") + page->title, open_setting, i});
    }
}
const SearchSource kSearch(search_rows);

}  // namespace

void show_script_tools() {
    g_scroll_to = "Script tools";
    g_open_items.insert(g_scroll_to);
}

void open_runtime_setting(Shell& s) {
    g_scroll_to = kRuntimeItem;
    g_open_items.insert(g_scroll_to);
    open_window(s, kWindow, "game");
}

}  // namespace echo::shell
