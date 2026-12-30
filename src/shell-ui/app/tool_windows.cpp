// The windows round the map: its panels (Scene, Details, the Library), open from the start, and the tool windows. All of them
// float, or dock beside the map or each other.
#include <ui/shell_layout.hpp>

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <exception>
#include <iterator>
#include <map>
#include <sstream>
#include <tuple>
#include <utility>

#include <imgui_internal.h>
#include <lucide_icons.h>

#include "dock_layout.hpp"
#include "edit_gate.hpp"
#include "import_window.hpp"
#include "kit_imgui.hpp"
#include "panels.hpp"
#include "shell.hpp"
#include "stage_timer.hpp"
#include "theme.hpp"
#include "tool_dock.hpp"
#include "typed_edit.hpp"
#include "ui_kit.hpp"
#include "ui_mode.hpp"

namespace echo::shell {
namespace {

enum class Place : u8 { Keep, Default, Float, Left, Right, Below };

struct ToolState {
    ToolWindow  spec;
    bool        from_shell{};   // of the table below, until a registration takes its place
    std::string name;           // "<icon>  <title>###tool_<id>"
    ImGuiID     window_id{};
    float       docked_width{};   // before its column's windows changed
    std::string page;
    bool        open{};
    bool        closing{};
    bool        ending_edit{};
    bool        focus{};
    bool        front{};         // its tab comes forward, the keys stay
    bool        over_window{};   // opened from the big window (Learn on the Maps page): drawn in front of it
    Place       place{Place::Keep};
};

// ---- The shell's own entries, with the bodies the editor already has

void draw_old_panel(Shell& s, std::string_view id) {
    for (const PanelSpec* panel : registered_panels()) {
        if (id == panel->id) return draw_panel_contents(s, *panel);
    }
}

struct Tab {
    const char* page;
    const char* title;
    const char* panel;
};
void draw_tabs(Shell& s, std::span<const Tab> tabs) {
    const auto asked = std::ranges::find_if(tabs, [](const Tab& tab) { return window_page() == tab.page; });
    const Tab& shown = asked != tabs.end() ? *asked : tabs.front();
    if (kit::BeginSegmented("##pages", kit::Size::Md)) {
        for (const Tab& tab : tabs) {
            if (kit::SegmentButton(ui::shown_text(tab.title), &tab == &shown)) set_window_page(tab.page);
        }
        kit::EndSegmented();
    }
    ImGui::Spacing();
    ImGui::BeginChild(shown.page);
    draw_old_panel(s, shown.panel);
    ImGui::EndChild();
}

void draw_lighting(Shell& s) {
    static constexpr Tab kTabs[] = {{"settings", "Settings", "Lighting"}, {"lights", "Lights", "LightList"}};
    draw_tabs(s, kTabs);
}

void draw_map_settings(Shell& s) {
    const std::span<const MapSection> sections = layout_detail::map_sections();
    if (sections.empty()) return;
    const auto        asked = std::ranges::find_if(sections, [](const MapSection& m) { return window_page() == m.id; });
    const MapSection& shown = asked != sections.end() ? *asked : sections.front();
    ImGui::BeginChild("sections", ImVec2(px(170), 0));
    for (const MapSection& section : sections) {
        ImGui::PushID(section.id);
        if (kit::NavItem(ui::shown_text(section.title), &section == &shown)) set_window_page(section.id);
        ImGui::PopID();
    }
    ImGui::EndChild();
    ImGui::SameLine(0.f, px(14));
    ImGui::BeginChild("section");
    kit::ReserveScrollbar();
    kit::PushFont(kit::Font::Heading);
    kit::TextUnformatted(ui::shown_text(shown.title));
    kit::PopFont();
    ImGui::PushID(shown.id);
    if (shown.body != nullptr) shown.body(s);
    ImGui::PopID();
    ImGui::EndChild();
}

std::vector<ToolState>& tools() {
    static std::vector<ToolState> all = [] {
        const ToolWindow table[] = {
            {.id = "scene", .title = "Scene", .icon = ICON_LC_LIST_TREE, .group = kToolsPanels, .order = 0, .size = {300, 620}, .least = {180, 160},
             .part = Part::Scene, .needs_map = false},
            {.id = "details", .title = "Details", .icon = ICON_LC_SLIDERS_HORIZONTAL, .group = kToolsPanels, .order = 1, .size = {340, 640}, .least = {240, 160},
             .part = Part::Details, .needs_map = false},
            {.id = "script", .title = "Script", .icon = ICON_LC_WORKFLOW, .group = kToolsEdit, .order = 1, .size = {1080, 700}, .least = {480, 320},
             .body = [](Shell& s) { draw_old_panel(s, "stock_scripts"); }, .workspace = "script"},
            {.id = "screens", .title = "Screens", .icon = ICON_LC_MONITOR, .group = kToolsEdit, .order = 2, .size = {1080, 700}, .least = {480, 320},
             .body = [](Shell& s) { draw_old_panel(s, "screens"); }, .workspace = "screen"},
            {.id = "library", .title = "Library", .icon = ICON_LC_LIBRARY, .group = kToolsPanels, .order = 2, .size = {760, 560}, .least = {360, 160},
             .part = Part::Library, .needs_map = false},
            {.id = "sounds", .title = "Sounds", .icon = ICON_LC_VOLUME_2, .group = kToolsEdit, .order = 4, .body = draw_own_sounds},
            {.id = "object_data", .title = "Object data", .icon = ICON_LC_DATABASE, .group = kToolsEdit, .order = 5, .size = {460, 660},
             .body = [](Shell& s) { draw_old_panel(s, "Inspector"); }},
            {.id = "map_settings", .title = "Map settings", .icon = ICON_LC_MAP, .group = kToolsMap, .order = 0, .size = {760, 600}, .least = {460, 260},
             .body = draw_map_settings},
            {.id = "lighting", .title = "Lighting", .icon = ICON_LC_SUN, .group = kToolsMap, .order = 1, .size = {520, 660}, .body = draw_lighting},
            {.id = "visibility", .title = "Visibility", .icon = ICON_LC_EYE, .group = kToolsMap, .order = 2, .size = {460, 600},
             .body = [](Shell& s) { draw_old_panel(s, "Visibility"); }},
            {.id = "check_map", .title = "Check map", .icon = ICON_LC_LIST_CHECKS, .group = kToolsCheck, .order = 0, .size = {720, 560}},
            {.id = "log", .title = "Log", .icon = ICON_LC_TERMINAL, .group = kToolsCheck, .order = 1, .size = {820, 420},
             .body = [](Shell& s) { draw_old_panel(s, "Console"); }, .needs_map = false},
            {.id = "history", .title = "History", .icon = ICON_LC_HISTORY, .group = kToolsCheck, .order = 2, .size = {360, 520}, .least = {260, 200},
             .body = [](Shell& s) { draw_old_panel(s, "undo_history"); }},
        };
        std::vector<ToolState> out;
        for (const ToolWindow& spec : table) out.push_back({.spec = spec, .from_shell = true, .open = spec.group == kToolsPanels});
        return out;
    }();
    return all;
}

std::vector<std::string>& registration_problems() {
    static std::vector<std::string> all;
    return all;
}

ToolState* find_tool(std::string_view id) {
    const auto at = std::ranges::find_if(tools(), [&](const ToolState& t) { return id == t.spec.id; });
    return at != tools().end() ? &*at : nullptr;
}

const char* window_name(ToolState& t) {
    if (t.name.empty()) {
        t.name = panel_window_title(t.spec.icon != nullptr ? t.spec.icon : "", t.spec.title, std::string("tool_") + t.spec.id);
        t.window_id = ImHashStr(t.name.c_str());
    }
    return t.name.c_str();
}

bool is_panel(const ToolState& t) { return t.spec.group == kToolsPanels; }

// By group, then order: the menu's rows. The panels come first.
std::vector<ToolState*> menu_tools() {
    std::vector<ToolState*> out;
    for (ToolState& t : tools()) {
        if (t.spec.group != kToolsHidden) out.push_back(&t);
    }
    std::ranges::stable_sort(out, {}, [](const ToolState* t) { return std::tuple(!is_panel(*t), t->spec.group, t->spec.order); });
    return out;
}

ToolState* g_drawn = nullptr;   // its body runs now
bool  g_show_all = false;
bool  g_clean_start = false;
bool  g_shutting_down = false;

bool can_show(const Shell& s, const ToolState& t) {
    return is_panel(t) ? !tool_dock::page_in_front() : !t.spec.needs_map || s.controller.session().is_open();
}

const ToolState* tool_of_window(const ImGuiWindow* window) {
    for (int depth = 0; window != nullptr && depth < 16; ++depth) {
        if (window->DockNodeAsHost != nullptr && window->DockNodeAsHost->VisibleWindow != nullptr) window = window->DockNodeAsHost->VisibleWindow;
        window = window->RootWindow;
        const auto at = std::ranges::find_if(tools(), [&](const ToolState& t) { return t.window_id != 0 && t.window_id == window->ID; });
        if (at != tools().end()) return &*at;
        if ((window->Flags & ImGuiWindowFlags_Popup) == 0) return nullptr;
        window = window->ParentWindow;   // a dropdown of the tool's
    }
    return nullptr;
}

// ---- The columns beside the map

using Group = u64;   // a bit for each of tools()

struct Column {
    ImGuiID                node{};
    Group                  shown{};
    std::map<Group, float> width;   // for each group of windows it has shown, at text scale 1
};
std::vector<Column> g_columns;

Column& column_of(ImGuiID node) {
    const auto at = std::ranges::find(g_columns, node, &Column::node);
    return at != g_columns.end() ? *at : g_columns.emplace_back(Column{.node = node});
}

template <class Visit>
void each_docked(const ImGuiDockNode& node, Visit&& visit) {
    for (const ImGuiDockNode* child : node.ChildNodes) {
        if (child != nullptr) each_docked(*child, visit);
    }
    for (const ImGuiWindow* window : node.Windows) {
        if (window->LastFrameActive + 1 < ImGui::GetFrameCount()) continue;   // just closed
        const auto at = std::ranges::find(tools(), window->ID, &ToolState::window_id);
        if (at != tools().end()) visit(*at, Group{1} << (at - tools().begin()), node);
    }
}

Group shown_in(const ImGuiDockNode& node) {
    Group out = 0;
    each_docked(node, [&](const ToolState&, Group bit, const ImGuiDockNode&) { out |= bit; });
    return out;
}

// Who stood there before keeps its width, a newcomer gets enough for its names. 0: nothing is shown there.
float share_out(ImGuiDockNode& node, Group before) {
    constexpr float kReadable = 320;
    float           width = 0;
    if (node.IsSplitNode()) {
        const float a = share_out(*node.ChildNodes[0], before), b = share_out(*node.ChildNodes[1], before);
        width = node.SplitAxis == ImGuiAxis_X && a > 0 && b > 0 ? a + b + ImGui::GetStyle().DockingSeparatorSize : std::max(a, b);
    } else {
        const bool stood_here = (shown_in(node) & before) != 0;
        each_docked(node, [&](const ToolState& t, Group bit, const ImGuiDockNode&) {
            if (!stood_here || (bit & before) != 0) width = std::max(width, stood_here ? t.docked_width : px(std::max(t.spec.least.x, kReadable)));
        });
    }
    if (width > 0) node.SizeRef.x = width;
    return width;
}

void fit_column(ImGuiDockNode& node) {
    const Group shown = shown_in(node);
    if (shown == 0) return;
    Column& column = column_of(node.ID);
    if (column.shown != 0 && column.shown != shown) {
        if (const auto known = column.width.find(shown); known != column.width.end()) node.SizeRef.x = std::round(known->second * ui_scale());
        else share_out(node, column.shown);
        ImGui::MarkIniSettingsDirty();
    } else {
        each_docked(node, [](ToolState& t, Group, const ImGuiDockNode& at) { t.docked_width = at.Size.x; });
    }
    column.shown = shown;
    column.width[shown] = node.SizeRef.x / ui_scale();   // also what the user dragged it to
}

// ---- One window

void draw_window_spec(Shell& s, const WindowSpec& spec) {
    const float gap = px(6);
    const float footer_h = spec.footer != nullptr ? ImGui::GetStyle().ItemSpacing.y + gap + px(kit::size::button_h) : 0;
    ImGui::BeginChild("body", ImVec2(0, -footer_h));
    kit::ReserveScrollbar();
    if (spec.body != nullptr) spec.body(s);
    ImGui::EndChild();
    if (spec.footer == nullptr) return;
    ImGui::SetCursorPosY(ImGui::GetCursorPosY() + gap);
    spec.footer(s);
}

std::optional<Bar> pages_bar(const ToolState& t) {
    return t.spec.workspace != nullptr ? layout_detail::workspace_bar(t.spec.workspace) : std::nullopt;
}

void draw_body(Shell& s, const ToolState& t) {
    if (const std::optional<Bar> bar = pages_bar(t); bar && layout_detail::draw_window_pages(s, *bar)) return;
    if (t.spec.part) return layout_detail::draw_part(s, *t.spec.part);
    if (t.spec.body != nullptr) return t.spec.body(s);
    if (const WindowSpec* spec = layout_detail::window_spec(t.spec.id)) draw_window_spec(s, *spec);
}

// A body that throws closes its own window; the map goes on.
void run_body(Shell& s, ToolState& t) {
    ImGuiErrorRecoveryState before;
    ImGui::ErrorRecoveryStoreState(&before);
    std::string why;
    try {
        draw_body(s, t);
        return;
    } catch (const std::exception& e) {
        why = e.what();
    } catch (...) {
        why = "unknown error";
    }
    ImGuiIO&   io = ImGui::GetIO();
    const bool asserts = std::exchange(io.ConfigErrorRecoveryEnableAssert, false);
    ImGui::ErrorRecoveryTryToRecoverState(&before);
    io.ConfigErrorRecoveryEnableAssert = asserts;
    t.open = false;
    log(s, LogLevel::Error, "The window \"" + std::string(t.spec.title) + "\" had an error and was closed: " + why);
}

// In the title bar, left of the X. It takes no room in the window.
bool title_button(const char* icon, const ui::UserText& tip) {
    ImGuiWindow* window = ImGui::GetCurrentWindow();
    if (window->SkipItems) return false;
    const ImRect  bar = window->TitleBarRect();
    const float   side = bar.GetHeight();
    const ImRect  box(ImVec2(bar.Max.x - side * 2 - px(4), bar.Min.y), ImVec2(bar.Max.x - side - px(4), bar.Max.y));
    const ImGuiID id = window->GetID("##title_button");
    bool          pressed = false;
    ImGui::PushClipRect(bar.Min, bar.Max, false);
    if (ImGui::ItemAdd(box, id, nullptr, ImGuiItemFlags_NoNav)) {
        bool hovered = false, held = false;
        pressed = ImGui::ButtonBehavior(box, id, &hovered, &held);
        if (hovered) window->DrawList->AddRectFilled(box.Min, box.Max, tok::bg_hover, px(4));
        const ImVec2 size = ImGui::CalcTextSize(icon);
        window->DrawList->AddText(ImVec2(box.GetCenter().x - size.x * 0.5f, box.GetCenter().y - size.y * 0.5f), hovered ? tok::text : tok::text_dim, icon);
        if (hovered) kit::SetTooltip(tip);
    }
    ImGui::PopClipRect();
    return pressed;
}

float overlap(ImRect a, const ImRect& b) {
    if (!a.Overlaps(b)) return 0;
    a.ClipWith(b);
    return a.GetArea();
}

// Over the map if it fits there, a little smaller if need be; else where it hides least of the other windows and the columns.
ImRect free_place(const ToolState& t, ImVec2 most) {
    const ImGuiViewport* screen = ImGui::GetMainViewport();
    const ImRect         work(screen->WorkPos, ImVec2(screen->WorkPos.x + screen->WorkSize.x, screen->WorkPos.y + screen->WorkSize.y));
    const ImRect         map = tool_dock::map_rect();
    ImVec2               size, from, room;
    for (const ImGuiAxis axis : {ImGuiAxis_X, ImGuiAxis_Y}) {
        const float wanted = std::min(px(t.spec.size[axis]), most[axis]);
        const float over_map = map.GetSize()[axis] - px(64);   // the rest lets the next windows stand a little aside
        const float least = std::min(px(t.spec.least[axis]), most[axis]);
        const bool  fits = over_map >= std::max(wanted * 0.75f, least);
        size[axis] = fits ? std::min(wanted, over_map) : wanted;
        from[axis] = (fits ? map : work).Min[axis];
        room[axis] = (fits ? map : work).GetSize()[axis] - size[axis];
        if (fits || axis == ImGuiAxis_X) continue;
        size.y = std::max(std::min(wanted, work.Max.y - map.Min.y), least);   // below the bars at the top, even if that makes it lower
        from.y = std::max(work.Min.y, std::min(map.Min.y, work.Max.y - size.y));
        room.y = work.Max.y - size.y - from.y;
    }
    constexpr int kColumns = 12, kRows = 8;
    const float   title = px(26);
    ImRect        best;
    float         least_hidden = FLT_MAX;
    for (int i = 0; i < (kColumns + 1) * (kRows + 1); ++i) {
        const ImVec2 at(from.x + room.x * static_cast<float>(i % (kColumns + 1)) / kColumns, from.y + room.y * static_cast<float>(i / (kColumns + 1)) / kRows);
        const ImRect here(at, ImVec2(at.x + size.x, at.y + size.y));
        const ImVec2 aside(here.GetCenter().x - map.GetCenter().x, here.GetCenter().y - map.GetCenter().y);
        float        hidden = here.GetArea() - overlap(here, map) + std::sqrt(ImLengthSqr(aside));
        for (const ToolState& other : tools()) {
            const ImGuiWindow* window = other.open && &other != &t ? ImGui::FindWindowByID(other.window_id) : nullptr;
            if (window == nullptr || !(window->Active || window->WasActive) || window->Hidden) continue;
            hidden += overlap(here, window->Rect()) * 2;
            if (std::abs(at.x - window->Pos.x) < title && std::abs(at.y - window->Pos.y) < title) hidden += here.GetArea() * 4;
        }
        if (hidden < least_hidden) least_hidden = hidden, best = here;
    }
    return best;
}

// Its place and size. Docking at a side of the map needs the window itself, so that side is only returned.
ImGuiDir place_next_window(ToolState& t) {
    const ImGuiViewport* screen = ImGui::GetMainViewport();
    const ImVec2         most(screen->WorkSize.x - px(24), screen->WorkSize.y - px(24));
    const bool           first = ImGui::FindWindowByID(t.window_id) == nullptr && ImGui::FindWindowSettingsByID(t.window_id) == nullptr;
    Place                place = std::exchange(t.place, Place::Keep);
    if (first || place == Place::Default || place == Place::Float) {
        const ImRect at = free_place(t, most);
        ImGui::SetNextWindowSize(at.GetSize());
        ImGui::SetNextWindowPos(at.Min);
    }
    ImGui::SetNextWindowSizeConstraints(ImVec2(std::min(px(t.spec.least.x), most.x), std::min(px(t.spec.least.y), most.y)), screen->WorkSize);
    if (t.spec.beside_map && (first || place == Place::Default)) place = Place::Right;
    if (place != Place::Keep) ImGui::SetNextWindowDockID(0, ImGuiCond_Always);
    switch (place) {
        case Place::Left:  return ImGuiDir_Left;
        case Place::Right: return ImGuiDir_Right;
        case Place::Below: return ImGuiDir_Down;
        default:           return ImGuiDir_None;
    }
}

bool stands_at(const ImRect& at, ImGuiDir side, const ImRect& map) {
    return side == ImGuiDir_Left ? at.Max.x <= map.Min.x : side == ImGuiDir_Right ? at.Min.x >= map.Max.x : at.Min.y >= map.Max.y;
}

// As a tab with the tool window that stands on that side already, else between the map and the panel there.
void dock_at(ToolState& t, ImGuiWindow* window, ImGuiDir side) {
    static int last_frame = -1;
    ImGuiDockNode* root = ImGui::DockBuilderGetNode(tool_dock::kBody);
    if (root == nullptr || root->CentralNode == nullptr) return;
    if (last_frame == ImGui::GetFrameCount()) {   // the next one has to see where this frame's went
        t.place = side == ImGuiDir_Left ? Place::Left : side == ImGuiDir_Right ? Place::Right : Place::Below;
        return;
    }
    last_frame = ImGui::GetFrameCount();
    ImGuiDockNode* middle = root->CentralNode;
    for (const ToolState& other : tools()) {
        const ImGuiWindow* there = other.open && !is_panel(other) && &other != &t ? ImGui::FindWindowByID(other.window_id) : nullptr;
        if (there == nullptr || is_panel(t) || there->DockNode == nullptr || ImGui::DockNodeGetRootNode(there->DockNode) != root) continue;
        if (stands_at(there->DockNode->Rect(), side, middle->Rect())) return ImGui::DockContextQueueDock(GImGui, root->HostWindow, there->DockNode, window, ImGuiDir_None, 0.f, false);
    }
    const ImGuiAxis axis = side == ImGuiDir_Down ? ImGuiAxis_Y : ImGuiAxis_X;
    const float     share = std::clamp(px(t.spec.size[axis]) / std::max(middle->Size[axis], 1.f), 0.2f, 0.45f);
    ImGui::DockContextQueueDock(GImGui, root->HostWindow, middle, window, side, side == ImGuiDir_Left ? share : 1.f - share, false);
}

struct PlaceRow {
    Place       place;
    const char* icon;
    const char* label;
};
constexpr PlaceRow kPlaces[] = {{Place::Float, ICON_LC_PICTURE_IN_PICTURE_2, "Let it float"},
                                {Place::Left, ICON_LC_PANEL_LEFT, "Dock left of the map"},
                                {Place::Right, ICON_LC_PANEL_RIGHT, "Dock right of the map"},
                                {Place::Below, ICON_LC_PANEL_BOTTOM, "Dock below the map"}};

void draw_place_menu(Shell& s, const ToolState& t) {
    if (!ImGui::BeginPopup("##place")) return;
    std::vector<MenuEntry> rows;
    for (const PlaceRow& row : kPlaces) {
        const u64 item = static_cast<u64>((&t - tools().data()) * std::ssize(kPlaces) + (&row - kPlaces));
        rows.push_back({.icon = row.icon, .label = row.label, .run_item = [](Shell&, u64 chosen) {
            tools()[static_cast<std::size_t>(chosen / std::size(kPlaces))].place = kPlaces[chosen % std::size(kPlaces)].place;
        }, .item = item});
    }
    draw_menu_entries(s, rows);
    ImGui::EndPopup();
}

// The editor got smaller, or the saved place was on a bigger screen.
void keep_on_screen() {
    const ImGuiWindow* window = ImGui::GetCurrentWindow();
    if (window->DockIsActive || ImGui::IsMouseDown(ImGuiMouseButton_Left)) return;
    const ImGuiViewport* screen = ImGui::GetMainViewport();
    const ImVec2 last(screen->WorkPos.x + screen->WorkSize.x - window->Size.x, screen->WorkPos.y + screen->WorkSize.y - window->Size.y);
    const ImVec2 at(std::max(std::min(window->Pos.x, last.x), screen->WorkPos.x), std::max(std::min(window->Pos.y, last.y), screen->WorkPos.y));
    if (at.x != window->Pos.x || at.y != window->Pos.y) ImGui::SetWindowPos(at);
}

void draw_tool(Shell& s, ToolState& t) {
    if (t.closing) {
        // A value still being typed is kept: its box is drawn until the frame after finish_typing() ended the edit.
        const bool typing = tool_of_window(GImGui->ActiveIdWindow) == &t && kit::finish_typing();
        const bool ended = std::exchange(t.ending_edit, typing);
        if (!typing && !ended) {
            t.open = t.closing = false;
            ImGui::MarkIniSettingsDirty();
            return;
        }
    }
    const char*    name = window_name(t);
    const ImGuiDir side = place_next_window(t);
    if (t.front) ImGui::SetNextWindowCollapsed(false);
    if (std::exchange(t.focus, false)) ImGui::SetNextWindowFocus();
    bool keep = true;
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, is_panel(t) ? ImVec2(px(10), px(6)) : ImVec2(px(12), px(10)));
    const bool shown = ImGui::Begin(name, &keep);
    ImGui::PopStyleVar();
    ImGuiWindow* window = ImGui::GetCurrentWindow();
    if (side != ImGuiDir_None) dock_at(t, window, side);
    else if (window->DockNode != nullptr && window->DockNode->IsCentralNode()) t.place = Place::Float;   // the middle is the map's
    if (t.front) {
        if (window->DockIsActive && window->DockNode->TabBar != nullptr) window->DockNode->TabBar->NextSelectedTabId = window->TabId;
        else ImGui::BringWindowToDisplayFront(window);
        t.front = !shown;
    }
    if (!window->DockIsActive) {
        if (title_button(ICON_LC_PANEL_RIGHT, "Dock it beside the map")) ImGui::OpenPopup("##place");
        draw_place_menu(s, t);
    }
    keep_on_screen();
    if (shown) {
        if (is_panel(t)) kit::ReserveScrollbar();
        StageTimer timer{t.spec.id};
        g_drawn = &t;
        run_body(s, t);
        g_drawn = nullptr;
    }
    ImGui::End();
    if (!keep) t.closing = true;
}

// A docked window has no title bar; its tab bar gets the button instead, for the window in front.
void draw_dock_buttons(Shell& s) {
    for (ToolState& t : tools()) {
        const ImGuiWindow* window = t.open ? ImGui::FindWindowByID(t.window_id) : nullptr;
        if (window == nullptr || !window->Active || !window->DockIsActive || window->DockNode == nullptr) continue;
        ImGuiDockNode* node = window->DockNode;
        if (node->VisibleWindow != window || node->HostWindow == nullptr || !ImGui::DockNodeBeginAmendTabBar(node)) continue;
        if (ImGui::TabItemButton(ICON_LC_PICTURE_IN_PICTURE_2, ImGuiTabItemFlags_Trailing | ImGuiTabItemFlags_NoTooltip)) ImGui::OpenPopup("##place");
        if (ImGui::IsItemHovered()) kit::SetTooltip("Let it float, or dock it elsewhere");
        draw_place_menu(s, t);
        ImGui::DockNodeEndAmendTabBar();
    }
}

// A right or middle click on the map flies or pans it: from then on its keys are meant.
void focus_clicked_map() {
    if (focused_tool().empty() || GImGui->HoveredWindow == nullptr) return;
    if (!ImGui::IsMouseClicked(ImGuiMouseButton_Right) && !ImGui::IsMouseClicked(ImGuiMouseButton_Middle)) return;
    ImGuiWindow* root = GImGui->HoveredWindow->RootWindow;
    if (std::strcmp(root->Name, "##layout") == 0) ImGui::FocusWindow(root);
}

std::string g_last_focused;   // where the keys went before the dialog in front

// ---- The Window menu

const char* needs_map(const Shell& s) { return s.controller.session().is_open() ? nullptr : "Open or make a map first"; }

void open_nth(Shell& s, u64 index) { open_tool(s, tools()[static_cast<std::size_t>(index)].spec.id); }

const char* group_name(int group) {
    switch (group) {
        case kToolsPanels: return "Main screen";
        case kToolsEdit: return "Edit";
        case kToolsMap:  return "Map";
        default:         return "Check";
    }
}

void close_all(Shell& s) {
    for (const ToolState& t : tools()) {
        if (!is_panel(t)) close_tool(s, t.spec.id);
    }
}

}  // namespace

ToolWindowRegistration::ToolWindowRegistration(const ToolWindow& spec) {
    ToolState* t = find_tool(spec.id);
    if (t == nullptr) tools().push_back({.spec = spec});
    else if (std::exchange(t->from_shell, false)) t->spec = spec;
    else registration_problems().push_back(std::string("two tool windows are called ") + spec.id);
}

void open_tool(Shell& s, std::string_view id, std::string_view page) {
    ToolState* t = find_tool(id);
    if (t == nullptr) return log(s, LogLevel::Error, "The window \"" + std::string(id) + "\" is not in this build.");
    if (!page.empty()) t->page = std::string(page);
    if (is_panel(*t)) show_map(s);
    t->open = true;
    t->closing = false;
    t->focus = true;
    if (t->over_window = layout_detail::big_window_is_open(); t->over_window) t->place = Place::Float;
    ImGui::MarkIniSettingsDirty();
}

void close_tool(Shell&, std::string_view id) {
    if (ToolState* t = find_tool(id)) t->closing = t->open;
}

bool tool_is_open(std::string_view id) {
    const ToolState* t = find_tool(id);
    return t != nullptr && t->open && !t->closing;
}

std::string_view focused_tool() {
    const ToolState* t = tool_of_window(GImGui->NavWindow);
    return t != nullptr && t->open && !is_panel(*t) ? std::string_view(t->spec.id) : std::string_view{};
}

void own_window_button(Shell& s, std::string_view id) {
    const ToolState* t = find_tool(id);
    if (t == nullptr) return;
    ImGui::PushID(t->spec.id);
    if (kit::IconButton("Open in its own window##own_window", ICON_LC_PICTURE_IN_PICTURE_2, "tool.own_window", tool_is_open(id))) open_tool(s, id);
    ImGui::PopID();
}

bool show_all_controls() { return g_show_all; }
void set_show_all_controls(bool on) {
    g_show_all = on;
    ImGui::MarkIniSettingsDirty();
}

void window_entries(Shell&, std::vector<MenuEntry>& out) {
    int group = kToolsHidden;
    for (const ToolState* t : menu_tools()) {
        if (std::exchange(group, t->spec.group) != t->spec.group) {
            out.push_back({});
            out.push_back({.label = group_name(group)});
        }
        out.push_back({.icon = t->open ? ICON_LC_CHECK : t->spec.icon, .label = t->spec.title, .unavailable = t->spec.needs_map ? needs_map : nullptr,
                       .run_item = open_nth, .item = static_cast<u64>(t - tools().data())});
    }
    out.push_back({});
    out.push_back({.label = "Show all controls", .run = [](Shell&) { set_show_all_controls(!show_all_controls()); },
                   .checked = [](const Shell&) { return show_all_controls(); }, .tip = "tool.show_all"});
    out.push_back({});
    out.push_back({.label = "Close all windows", .run = close_all});
    out.push_back({.label = "Reset windows", .run = [](Shell&) { reset_layout(); }, .tip = "tool.reset"});
}

void reset_tools() {
    g_columns.clear();
    for (ToolState& t : tools()) {
        t.closing = t.open && !is_panel(t);
        t.open |= is_panel(t);
        t.place = is_panel(t) ? Place::Keep : Place::Default;
        ImGui::ClearWindowSettings(window_name(t));
    }
}

void draw_tool_windows(Shell& s) {
    if (std::exchange(g_clean_start, false)) ImGui::MarkIniSettingsDirty();   // from now on the file says that the editor is running
    focus_clicked_map();
    for (ToolState& t : tools()) {
        if (t.over_window && layout_detail::big_window_is_open()) continue;   // draw_tools_over_window's
        t.over_window = false;
        if (t.open && can_show(s, t)) draw_tool(s, t);
        else if (std::exchange(t.closing, false)) t.open = false;
    }
    draw_dock_buttons(s);
    if (!dialog_is_open()) g_last_focused = std::string(focused_tool());
}

const char* tool_dock::window_name(std::string_view id) { return echo::shell::window_name(*find_tool(id)); }

void tool_dock::bring_forward(std::string_view id) {
    ToolState* t = find_tool(id);
    if (!t->open || t->closing) ImGui::MarkIniSettingsDirty();
    t->open = t->front = true;
    t->closing = false;
}

bool tool_dock::map_has_keys() {
    if (!new_layout()) return ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows);
    const ImGuiWindow* window = GImGui->NavWindow;
    if (window == nullptr) return false;
    const ToolState* t = tool_of_window(window);
    return t != nullptr ? is_panel(*t) : std::strcmp(window->RootWindowPopupTree->Name, "##layout") == 0;
}

void tool_dock::adopt_old_dock() {
    constexpr ImGuiID kOldDock = 0x700D0C4B;
    if (ImGui::DockBuilderGetNode(kOldDock) == nullptr) return;
    for (ToolState& t : tools()) {
        const ImGuiWindowSettings* saved = ImGui::FindWindowSettingsByID(ImHashStr(echo::shell::window_name(t)));
        ImGuiDockNode*             node = saved != nullptr && saved->DockId != 0 ? ImGui::DockBuilderGetNode(saved->DockId) : nullptr;
        if (node != nullptr && ImGui::DockNodeGetRootNode(node)->ID == kOldDock) t.place = Place::Right;
    }
    ImGui::DockBuilderRemoveNode(kOldDock);
}

void tool_dock::fit_columns(const ImGuiDockNode& middle) {
    std::vector<ImGuiID> there;
    for (const ImGuiDockNode* node = &middle; node->ParentNode != nullptr; node = node->ParentNode) {
        const ImGuiDockNode& parent = *node->ParentNode;
        ImGuiDockNode*       column = parent.ChildNodes[parent.ChildNodes[0] == node ? 1 : 0];
        if (parent.SplitAxis != ImGuiAxis_X || column == nullptr) continue;
        there.push_back(column->ID);
        fit_column(*column);
    }
    // ImGui gives a removed column's number to the next one.
    std::erase_if(g_columns, [&](const Column& c) { return std::ranges::find(there, c.node) == there.end(); });
}

bool tool_dock::still_drawn(std::string_view id) {
    const ToolState* t = find_tool(id);
    return t != nullptr && t->open;
}

void layout_shutting_down() { g_shutting_down = true; }

namespace layout_detail {

void draw_tools_over_window(Shell& s) {
    for (ToolState& t : tools()) {
        if (!t.over_window || !t.open || !can_show(s, t)) continue;
        if (focused_tool() == t.spec.id && ImGui::GetActiveID() == 0 && ImGui::IsKeyPressed(ImGuiKey_Escape, false)) t.closing = true;
        draw_tool(s, t);
    }
}

void tool_problems(std::vector<std::string>& out) {
    out.insert(out.end(), registration_problems().begin(), registration_problems().end());
    const std::size_t listed = menu_tools().size();
    if (listed > kMaxToolWindows) out.push_back("the Window menu has " + std::to_string(listed) + " windows; at most " + std::to_string(kMaxToolWindows));
    for (const ToolState& t : tools()) {
        if (t.spec.body == nullptr && !t.spec.part && window_spec(t.spec.id) == nullptr) out.push_back(std::string("the tool window ") + t.spec.id + " has nothing to show");
    }
}

std::string_view keys_tool() { return dialog_is_open() ? std::string_view(g_last_focused) : focused_tool(); }

std::string_view tool_with_pages(Bar bar) {
    const auto at = std::ranges::find_if(tools(), [&](const ToolState& t) { return pages_bar(t) == bar; });
    return at != tools().end() ? std::string_view(at->spec.id) : std::string_view{};
}

bool         has_tool(std::string_view id) { return find_tool(id) != nullptr; }
bool         drawing_tool() { return g_drawn != nullptr; }
std::string& drawn_tool_page() { return g_drawn->page; }
void         close_drawn_tool() { g_drawn->closing = true; }

// "clean" comes first: after a crash no window opens, so a broken one can't stop the start.
void write_tool_lines(ImGuiTextBuffer& out) {
    out.appendf("clean=%d\nshow_all=%d\n", g_shutting_down ? 1 : 0, g_show_all ? 1 : 0);
    for (const ToolState& t : tools()) {
        if (t.open != is_panel(t)) out.appendf("tool %s=%d\n", t.spec.id, t.open ? 1 : 0);   // what isn't as at the first start
    }
    for (const Column& column : g_columns) {
        for (const auto& [group, width] : column.width) {
            out.appendf("beside 0x%08X=%.3f,%d", column.node, width, group == column.shown ? 1 : 0);
            for (std::size_t i = 0; i < tools().size(); ++i) {
                if ((group >> i & 1) != 0) out.appendf(" %s", tools()[i].spec.id);
            }
            out.append("\n");
        }
    }
}

static void read_column_width(ImGuiID node, float width, bool shown, const char* ids) {
    if (!(width > 0 && width < 20000)) return;
    Group              group = 0;
    std::istringstream names(ids);
    for (std::string id; names >> id;) {
        const ToolState* t = find_tool(id);
        if (t == nullptr) return;
        group |= Group{1} << (t - tools().data());
    }
    if (group == 0) return;
    Column& column = column_of(node);
    column.width[group] = width;
    if (shown) column.shown = group;
}

bool read_tool_line(const char* line) {
    int  value = 0;
    char id[48]{};
    if (sscanf_s(line, "clean=%d", &value) == 1) {
        g_clean_start = value != 0;
        return true;
    }
    if (sscanf_s(line, "show_all=%d", &value) == 1) {
        g_show_all = value != 0;
        return true;
    }
    ImGuiID node = 0;
    float   width = 0;
    int     ids = 0;
    if (sscanf_s(line, "beside 0x%X=%f,%d%n", &node, &width, &value, &ids) == 3) {
        read_column_width(node, width, value != 0, line + ids);
        return true;
    }
    if (sscanf_s(line, "tool %47[^=]=%d", id, static_cast<unsigned>(sizeof id), &value) != 2) return false;
    if (ToolState* t = find_tool(id)) {
        t->open = g_clean_start ? value != 0 : is_panel(*t);
        t->place = Place::Keep;   // the file has it
    }
    return true;
}

}  // namespace layout_detail

}  // namespace echo::shell
