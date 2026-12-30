// The new layout's one search box, Ctrl+K: commands, settings, objects in the map and Library items. The rows come from
// collect_search_rows, their other words from data/ui/search_words.tsv.
#include "search_box.hpp"

#include <algorithm>
#include <cfloat>
#include <fstream>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

#include <imgui.h>
#include <imgui_internal.h>
#include <lucide_icons.h>
#include <ui/scene_groups.hpp>
#include <ui/shell_layout.hpp>

#include "command_hooks.hpp"
#include "import_window.hpp"
#include "kit_imgui.hpp"
#include "panels.hpp"
#include "scene_part.hpp"
#include "scene_presets.hpp"
#include "screens_page.hpp"
#include "shell.hpp"
#include "theme.hpp"
#include "ui_kit.hpp"
#include "user_hidden.hpp"
#include "viewport_tools.hpp"

namespace echo::shell {
namespace {

constexpr int         kVisibleRows = 10;
constexpr std::size_t kRemembered = 6;
constexpr int         kFocusLandFrames = 3;   // a keyboard request reaches the field a frame or two later

struct Used {
    std::string name, where;   // no `where`: a dropdown's row, known by its name alone
};

struct Box {
    std::vector<SearchRow>   rows;
    std::vector<std::string> names, words;   // per row: its name, and its name with its other words, as folded() makes them
    std::vector<std::size_t> found;
    std::vector<Used>        used;           // newest first
    char                     query[128]{};
    bool                     open{}, focus_field{}, field_active{}, scroll_to_picked{};
    std::size_t              picked{};
    int                      focus_frame{-10};
    ImVec2                   anchor{};
    float                    width{};
};
Box g_box;

// " finish lighting": lower case, one space before every word, so finding " fin" finds the start of a word.
std::string folded(std::string_view text) {
    std::string out;
    bool        in_word = false;
    for (const char c : text) {
        const bool letter = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || static_cast<unsigned char>(c) >= 0x80;
        if (letter && !in_word) out += ' ';
        if (letter) out += c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
        in_word = letter;
    }
    return out;
}

const std::unordered_map<std::string, std::string>& other_words() {
    static const std::unordered_map<std::string, std::string> kWords = [] {
        std::unordered_map<std::string, std::string> words;
        std::ifstream                                file(ui::executable_dir() / "ui" / "search_words.tsv");
        for (std::string line; std::getline(file, line);) {
            const std::size_t tab = line.find('\t');
            if (line.starts_with('#') || tab == std::string::npos) continue;
            words[line.substr(0, tab)] += folded(std::string_view(line).substr(tab + 1));
        }
        return words;
    }();
    return kWords;
}

}  // namespace

std::string_view other_search_words(std::string_view name) {
    const auto it = other_words().find(std::string(name));
    return it != other_words().end() ? std::string_view(it->second) : std::string_view();
}

namespace {

// Each typed word with the space before it. Filler words count only when nothing else was typed.
std::vector<std::string> typed_words() {
    static constexpr std::string_view kFillers[] = {" a", " the", " my", " to", " how", " make", " put"};
    const std::string        text = folded(g_box.query);
    std::vector<std::string> all, kept;
    for (std::size_t at = 0; at < text.size();) {
        const std::size_t end = std::min(text.find(' ', at + 1), text.size());
        all.push_back(text.substr(at, end - at));
        if (std::ranges::find(kFillers, all.back()) == std::end(kFillers)) kept.push_back(all.back());
        at = end;
    }
    return kept.empty() ? all : kept;
}

bool has_every(const std::string& text, const std::vector<std::string>& words) {
    return std::ranges::all_of(words, [&](const std::string& word) { return text.find(word) != std::string::npos; });
}

void list_used() {
    for (const Used& used : g_box.used) {
        const auto row = std::ranges::find_if(g_box.rows, [&](const SearchRow& r) { return r.name == used.name && (used.where.empty() || r.where == used.where); });
        if (row == g_box.rows.end()) continue;
        const std::size_t at = static_cast<std::size_t>(row - g_box.rows.begin());
        if (std::ranges::find(g_box.found, at) == g_box.found.end()) g_box.found.push_back(at);
    }
}

void refind() {
    g_box.found.clear();
    g_box.picked = 0;
    g_box.scroll_to_picked = true;
    const std::vector<std::string> typed = typed_words();
    if (typed.empty()) return list_used();
    // What the user can do comes before the many objects and Library items; in each, a name beats another word.
    const auto rank = [&](std::size_t i) {
        const std::string& name = g_box.names[i];
        const std::string& where = g_box.rows[i].where;
        const int          by_name = !has_every(name, typed) ? 2 : name.starts_with(typed.front()) ? 0 : 1;
        return by_name + (where.starts_with("Scene") || where.starts_with("Library >") ? 3 : 0);
    };
    std::vector<std::pair<int, std::size_t>> ranked;
    for (std::size_t i = 0; i < g_box.rows.size(); ++i)
        if (has_every(g_box.words[i], typed)) ranked.push_back({rank(i), i});
    std::ranges::sort(ranked);
    for (const auto& [_, i] : ranked) g_box.found.push_back(i);
}

void open_box(Shell& s) {
    g_box.open = true;
    g_box.rows.clear();
    g_box.names.clear();
    g_box.words.clear();
    collect_search_rows(s, g_box.rows);
    for (const SearchRow& row : g_box.rows) {
        g_box.names.push_back(folded(row.name));
        std::string words = g_box.names.back();
        if (const auto other = other_words().find(row.name); other != other_words().end()) words += other->second;
        if (!row.also.empty()) words += " " + folded(row.also);
        g_box.words.push_back(std::move(words));
    }
    refind();
}

void close_box() {
    g_box.open = false;
    g_box.focus_field = false;
    g_box.query[0] = '\0';
}

void remember(Used used) {
    std::erase_if(g_box.used, [&](const Used& u) { return u.name == used.name; });
    g_box.used.insert(g_box.used.begin(), std::move(used));
    if (g_box.used.size() > kRemembered) g_box.used.pop_back();
}

bool draw_row(const SearchRow& row, bool picked, float height) {
    const float  width = ImGui::GetContentRegionAvail().x;
    const ImVec2 at = ImGui::GetCursorScreenPos();
    const bool   clicked = ImGui::Selectable("##row", picked, 0, ImVec2(width, height));
    ImDrawList*  draw = ImGui::GetWindowDrawList();
    const float  y = at.y + (height - ImGui::GetFontSize()) * 0.5f;
    const float  where_w = ImGui::CalcTextSize(row.where.c_str()).x, where_x = at.x + width - where_w - px(9);
    if (row.icon != nullptr) draw->AddText(ImVec2(at.x + px(9), y), tok::text_dim, row.icon);
    draw->PushClipRect(at, ImVec2(where_x - px(10), at.y + height), true);
    draw->AddText(ImVec2(at.x + px(34), y), tok::text, ui::shown_text(row.name).c_str());
    draw->PopClipRect();
    draw->AddText(ImVec2(where_x, y), tok::text_dim, ui::shown_text(row.where).c_str());
    return clicked;
}

std::optional<std::size_t> draw_found() {
    if (g_box.found.empty()) {
        kit::TextWrapped(g_box.query[0] == '\0' ? kit::text("Type what you want to do or find, such as text, copy or sky.")
                                                : kit::text("Nothing found. Try another word, or File, Help."));
        return std::nullopt;
    }
    std::optional<std::size_t> clicked;
    const float                height = px(28);
    if (g_box.query[0] == '\0') kit::TextDisabled("Used last");
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0, 0));
    ImGui::BeginChild("##found", ImVec2(0.f, height * static_cast<float>(std::min<std::size_t>(g_box.found.size(), kVisibleRows))));
    if (std::exchange(g_box.scroll_to_picked, false)) {
        const float y = static_cast<float>(g_box.picked) * height;
        if (y < ImGui::GetScrollY()) ImGui::SetScrollY(y);
        else if (y + height > ImGui::GetScrollY() + ImGui::GetWindowHeight()) ImGui::SetScrollY(y + height - ImGui::GetWindowHeight());
    }
    ImGuiListClipper clipper;
    clipper.Begin(static_cast<int>(g_box.found.size()), height);
    while (clipper.Step()) {
        for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i) {
            ImGui::PushID(i);
            const std::size_t at = static_cast<std::size_t>(i);
            if (draw_row(g_box.rows[g_box.found[at]], at == g_box.picked, height)) clicked = at;
            ImGui::PopID();
        }
    }
    ImGui::EndChild();
    ImGui::PopStyleVar();
    return clicked;
}

std::optional<std::size_t> read_keys() {
    if (ImGui::IsKeyPressed(ImGuiKey_Escape, false)) {
        close_box();
        return std::nullopt;
    }
    const std::size_t count = g_box.found.size();
    if (count == 0) return std::nullopt;
    const bool down = ImGui::IsKeyPressed(ImGuiKey_DownArrow), up = ImGui::IsKeyPressed(ImGuiKey_UpArrow);
    if (down) g_box.picked = (g_box.picked + 1) % count;
    if (up) g_box.picked = (g_box.picked + count - 1) % count;
    g_box.scroll_to_picked |= down || up;
    const bool enter = ImGui::IsKeyPressed(ImGuiKey_Enter, false) || ImGui::IsKeyPressed(ImGuiKey_KeypadEnter, false);
    return enter ? std::optional(g_box.picked) : std::nullopt;
}

// ---- Rows no button or list has: what the Library and Details hold, and commands found only here

struct Door {
    const char* icon;
    const char* name;
    const char* where;
    void        (*run)(Shell&, u64);
};

void show_details(Shell& s, std::string_view section) {
    const ui::Selection& picked = s.controller.selection();
    if (picked.actors().empty() && picked.lights().empty()) return message(s, "Click an object in the map first. This is in Details then.");
    open_details(s, section);
}

}  // namespace

void run_registered(Shell& s, std::string_view id) {
    const std::span<const ExtCommand> all = ext_commands();
    const auto                        command = std::ranges::find(all, id, &ExtCommand::id);
    if (command == all.end()) return;
    const std::string why = command->unavailable != nullptr ? command->unavailable(s) : std::string();
    if (why.empty()) command->run(s);
    else message(s, why);
}

namespace {

constexpr Door kDoors[] = {
    {ICON_LC_MOVE_3D, "Position and size", "Details", [](Shell& s, u64) { show_details(s, "position"); }},
    {ICON_LC_PALETTE, "Colour and shine", "Details > Look", [](Shell& s, u64) { show_details(s, "look"); }},
    {ICON_LC_HAND, "What players can do with it", "Details > Behaviour", [](Shell& s, u64) { show_details(s, "behaviour"); }},
    {ICON_LC_BOX, "Model", "Details", [](Shell& s, u64) { show_details(s, "model"); }},
    {ICON_LC_LAYERS, "Detail and Quest", "Details", [](Shell& s, u64) { show_details(s, "quest"); }},
    {ICON_LC_BOX, "Add an object", "Library", [](Shell& s, u64) { open_library(s, "props"); }},
    {ICON_LC_SHAPES, "Add a shape", "Library", [](Shell& s, u64) { open_library(s, "shapes"); }},
    {ICON_LC_LIGHTBULB, "Add a light", "Library", [](Shell& s, u64) { open_library(s, "lights"); }},
    {ICON_LC_MAP_PIN, "Add a spawn, goal or trigger", "Library", [](Shell& s, u64) { open_library(s, "gameplay"); }},
    {ICON_LC_MONITOR, "Add a screen", "Library", [](Shell& s, u64) { open_library(s, "screens"); }},
    {ICON_LC_MONITOR, "The game's menu screens", "Maps > Open", [](Shell& s, u64) { choose_menu_screen(s); }},
    {ICON_LC_WORKFLOW, "Add a script", "Library", [](Shell& s, u64) { open_library(s, "scripts"); }},
    {ICON_LC_VOLUME_2, "Add a sound", "Library", [](Shell& s, u64) { open_library(s, "sounds"); }},
    {ICON_LC_SPARKLES, "Add an effect", "Library", [](Shell& s, u64) { open_library(s, "effects"); }},
    {ICON_LC_PALETTE, "Change the material", "Library", [](Shell& s, u64) { open_library(s, "materials"); }},
    {ICON_LC_IMPORT, "Import your own files", "Library", [](Shell& s, u64) { open_import(s); }},
    {ICON_LC_LIGHTBULB, "Place a model with its lights", "Library > Mine, right-click the model", [](Shell& s, u64) { open_library(s, "mine"); }},
    {ICON_LC_CLOCK, "Props you used last", "Library > Props", [](Shell& s, u64) { open_library(s, "props"); }},
    {ICON_LC_MAP_PIN, "Select all spawns of a team", "Map settings > Teams", [](Shell& s, u64) { open_map_section(s, "teams"); }},
    {ICON_LC_COPY, "Copy or paste a script's values", "Details > Script, right-click it", [](Shell& s, u64) { show_details(s, "script"); }},
    {ICON_LC_COPY, "Copy an object's id", "Right-click the object", [](Shell& s, u64) { copy_object_id(s); }},
    {ICON_LC_SCAN_EYE, "See what players in a zone see", "Right-click the zone", [](Shell& s, u64) { see_from_zone(s); }},
    {ICON_LC_FOLDER, "Close all folders", "Scene list, right-click below it", [](Shell& s, u64) { close_all_folders(s); }},
    {ICON_LC_LAYERS, "Group the scene list by type", "Scene list, right-click below it", [](Shell& s, u64) { toggle_group_by_type(s); }},
    {ICON_LC_HAND, "Your own words for what an object stops", "Details > Advanced > Collision", [](Shell& s, u64) { show_details(s, "advanced"); }},
    {ICON_LC_BOX, "The raw data of an object", "Details > Advanced > Every stored value", [](Shell& s, u64) { show_details(s, "advanced"); }},
    {ICON_LC_LIGHTBULB, "A light's group number and id in scripts", "Details > Advanced", [](Shell& s, u64) { show_details(s, "advanced"); }},
    {ICON_LC_EYE, "Show all hidden objects", "Scene list", [](Shell& s, u64) { show_all(s); }},
    {ICON_LC_BOX_SELECT, "Select what moves with it", "Right-click the object", [](Shell& s, u64) { run_registered(s, "select.children"); }},
    {ICON_LC_BOX_SELECT, "Select what it moves with", "Right-click the object", [](Shell& s, u64) { run_registered(s, "select.parent"); }},
    {ICON_LC_BOX_SELECT, "Select all with this material", "Only here", [](Shell& s, u64) { select_similar(s, ui::SimilarBy::Material); }},
};

const SearchSource kSearch([](Shell& s, std::vector<SearchRow>& out) {
    if (!s.session().is_open()) return;
    for (const Door& door : kDoors) out.push_back({door.icon, door.name, door.where, door.run});
});

}  // namespace

void note_search_used(std::string_view name) { remember({std::string(name), {}}); }

void focus_search_box(Shell& s) {
    if (!g_box.open) open_box(s);
    g_box.focus_field = true;
}

void draw_search_box(Shell& s, float width) {
    const ImGuiID field = ImGui::GetID("##command_search");
    const bool    was_active = ImGui::GetActiveID() == field;
    if (std::exchange(g_box.focus_field, false) && !was_active) {
        ImGui::SetKeyboardFocusHere();
        g_box.focus_frame = ImGui::GetFrameCount();
    }
    const ImVec2 at = ImGui::GetCursorScreenPos();
    ImGui::SetNextItemWidth(width);
    const bool changed = kit::SearchField("##command_search", g_box.query, sizeof g_box.query, "Search", "Ctrl+K");
    const bool active = ImGui::GetActiveID() == field;
    if (active && !g_box.open) open_box(s);
    else if (changed) refind();
    g_box.anchor = ImVec2(at.x, at.y + ImGui::GetFrameHeight() + px(4));
    g_box.width = width;
    g_box.field_active = active || was_active;
}

void draw_search_results(Shell& s) {
    if (!g_box.open) return;
    const ImGuiViewport* screen = ImGui::GetMainViewport();
    const float          width = std::max(g_box.width, px(460));
    ImGui::SetNextWindowPos(ImVec2(std::min(g_box.anchor.x, screen->WorkPos.x + screen->WorkSize.x - width - px(8)), g_box.anchor.y));
    ImGui::SetNextWindowSizeConstraints(ImVec2(width, 0.f), ImVec2(width, FLT_MAX));
    // The field keeps the keyboard; taking the focus as this appears would end the typing.
    constexpr ImGuiWindowFlags kFlags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoDocking | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoNavInputs
                                        | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoFocusOnAppearing;
    std::optional<std::size_t> chosen;
    if (kit::Begin(kit::label("Search###SearchResults"), nullptr, kFlags)) {
        ImGui::BringWindowToDisplayFront(ImGui::GetCurrentWindow());
        chosen = draw_found();
        const bool focused = ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows);
        if (!chosen && (focused || g_box.field_active)) chosen = read_keys();
        const bool landing = ImGui::GetFrameCount() - g_box.focus_frame <= kFocusLandFrames;
        const bool keep = g_box.field_active || g_box.focus_field || focused || landing || ImGui::IsWindowHovered(ImGuiHoveredFlags_RootAndChildWindows);
        if (!keep && !chosen) close_box();
    }
    ImGui::End();
    if (!chosen) return;
    const SearchRow row = g_box.rows[g_box.found[*chosen]];
    close_box();
    remember({row.name, row.where});
    row.run(s, row.arg);
}

}  // namespace echo::shell
