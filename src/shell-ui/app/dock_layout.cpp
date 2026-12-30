#include "stage_timer.hpp"
#include "collision_overlay_ui.hpp"
#include "dock_layout.hpp"
#include "edit_gate.hpp"
#include "add_catalog.hpp"

#include "bake_ui.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <string>
#include <utility>
#include <vector>

#include <imgui_internal.h>
#include <ui/preflight.hpp>
#include <ui/shell_layout.hpp>

#include "alloc_counter.hpp"
#include "commands.hpp"
#include "editors/media_editors.hpp"
#include "file_editor_api.hpp"
#include "cost_meter.hpp"
#include "frame_hooks.hpp"
#include "lighting_hooks.hpp"
#include "play_panel.hpp"
#include "prefs_hooks.hpp"
#include "hierarchy_state.hpp"
#include "import_window.hpp"
#include "job_strip.hpp"
#include "library_part.hpp"
#include "maps_window.hpp"
#include "new_layout.hpp"
#include "panels.hpp"
#include "play_export.hpp"
#include "ready_lines.hpp"
#include "ui_frame_probe.hpp"
#include "ui_kit.hpp"
#include "ui_mode.hpp"
#include "validation_panel.hpp"
#include "viewport_hooks.hpp"
#include "viewport_tools.hpp"

namespace echo::shell {
namespace {

struct Panel {
    PanelSpec   spec;
    std::string window;   // "<icon>  <title>###<id>": "###" keeps the dock slot independent of the title
    bool        open{true};
    bool (*new_frame_shown_when)(const Shell&){};
    int         front_request{};   // show_panel's sequence number while its tab is still to be brought forward
    int         front_frame{};
};

// The §4.2 workspace presets for the panels that exist today. A panel left at the PanelSpec defaults and not listed
// here opens on demand only (modes 0): no mode opens it, and a mode switch keeps it only if the user opened it.
struct ModePreset {
    std::string_view id;
    ModeMask         modes;
    ModeMask         focus_in;
    bool (*new_frame_shown_when)(const Shell&){};
};

constexpr ModeMask kBuild = mode_bit(UiMode::Build), kLight = mode_bit(UiMode::Light), kScript = mode_bit(UiMode::Script),
                   kScreens = mode_bit(UiMode::Screens), kGamemode = mode_bit(UiMode::Gamemode),
                   kPublish = mode_bit(UiMode::Publish);
constexpr ModeMask kSceneModes = kBuild | kLight | kScript | kScreens | kGamemode;

constexpr ModePreset kModePresets[] = {
    {"Viewport", kBuild | kLight | kGamemode | kPublish, kBuild | kLight | kGamemode | kPublish},
    {"graph", kScript, kScript},
    {"screens", kScreens, kScreens},
    {"Hierarchy", kSceneModes, kBuild | kLight | kScreens | kGamemode},
    {"undo_history", kBuild, 0},
    {"node_library", kScript, kScript},
    {"Inspector", kSceneModes, kBuild | kScript | kScreens},   // Light mode fronts the Lighting hub in its dock
    {"Faces", kBuild, 0, face_mode},
    {"Gamemode", kGamemode, kGamemode},
    {"Play", kPublish, kPublish},
};

void apply_mode_preset(Panel& panel) {
    if (panel.spec.modes != kAllModes || panel.spec.focus_in != 0) return;
    const auto preset = std::ranges::find(kModePresets, std::string_view(panel.spec.id), &ModePreset::id);
    if (preset == std::end(kModePresets)) {
        panel.spec.modes = 0;
        return;
    }
    panel.spec.modes = preset->modes;
    panel.spec.focus_in = preset->focus_in;
    panel.new_frame_shown_when = preset->new_frame_shown_when;
}

struct PanelRegistry {
    std::vector<Panel>       panels;
    std::vector<std::string> duplicates;
    bool                     sorted{};
};

// Function-local so registrations from other translation units never run before it exists.
PanelRegistry& registry() {
    static PanelRegistry instance;
    return instance;
}

std::vector<Panel>& panels() {
    PanelRegistry& r = registry();
    if (!r.sorted) {
        std::stable_sort(r.panels.begin(), r.panels.end(), [](const Panel& a, const Panel& b) {
            // Registration runs in static-init order, which the link decides: an order tie must not pick a dock's front tab.
            if (a.spec.slot != b.spec.slot) return a.spec.slot < b.spec.slot;
            if (a.spec.order != b.spec.order) return a.spec.order < b.spec.order;
            return std::string_view(a.spec.id) < std::string_view(b.spec.id);
        });
        r.sorted = true;
    }
    return r.panels;
}


// An alias stands for its target only in the new frame; in classic it is still a panel of its own.
const char* alias_target(const PanelSpec& spec) { return new_frame() ? spec.alias_of : nullptr; }

// The panel has a window in the frame this run draws.
bool has_window(const PanelSpec& spec) {
    return alias_target(spec) == nullptr && (spec.frames & (new_frame() ? kNewFrame : kClassicFrame)) != 0;
}

std::string g_alias_target;
int         g_alias_tab = -1;

// Set when last frame's labelled toolbar did not fit the window: the buttons then show only their icons.
bool  g_toolbar_icons_only = false;
float g_toolbar_hidden_label_w = 0.f;

ChromeCost  g_chrome_cost;
bool        g_count_chrome_allocations = false;
std::string g_float_next;   // show_panel_floating: undocked by its next Begin

int  g_front_sequence = 0;
bool g_front_pending = false;

// The panels show_panel opened that have not been brought forward yet, oldest request first.
std::vector<std::string> panels_asked_forward() {
    std::vector<const Panel*> asked;
    for (const Panel& panel : panels()) {
        if (panel.open && panel.front_request != 0) asked.push_back(&panel);
    }
    std::ranges::sort(asked, {}, &Panel::front_request);
    std::vector<std::string> ids;
    ids.reserve(asked.size());
    for (const Panel* panel : asked) ids.emplace_back(panel->spec.id);
    return ids;
}

// SetWindowFocus does nothing for a window that does not exist yet (opened this frame), and focus selects only one
// tab. So each panel show_panel asked for gets its tab selected in its own dock node once the tab exists; within a
// node the latest request wins. Runs after the panels' Begin calls.
void bring_requested_tabs_forward() {
    if (!g_front_pending) return;
    constexpr int kGiveUpFrames = 10;
    // A sibling opened in the same mode switch joins the node a frame after its Begin and selects itself as a new tab.
    constexpr int kHoldFrames = 3;
    struct Request {
        Panel*         panel;
        ImGuiWindow*   window;
        ImGuiDockNode* node;
    };
    std::array<Request, 16> requests;
    std::size_t             count = 0;
    const int               frame = ImGui::GetFrameCount();
    g_front_pending = false;
    for (Panel& panel : panels()) {
        if (panel.front_request == 0) continue;
        if (!panel.open || frame - panel.front_frame > kGiveUpFrames) {
            panel.front_request = 0;
            continue;
        }
        g_front_pending = true;
        ImGuiWindow* window = ImGui::FindWindowByName(panel.window.c_str());
        if (window == nullptr || !window->Active || count == requests.size()) continue;
        requests[count++] = {&panel, window, window->DockIsActive ? window->DockNode : nullptr};
    }
    std::sort(requests.begin(), requests.begin() + count,
              [](const Request& a, const Request& b) { return a.panel->front_request < b.panel->front_request; });
    for (std::size_t i = 0; i < count; ++i) {
        const Request& r = requests[i];
        const bool superseded = std::any_of(requests.begin() + i + 1, requests.begin() + count,
                                            [&](const Request& later) { return r.node != nullptr && later.node == r.node; });
        if (superseded) {
            r.panel->front_request = 0;
            continue;
        }
        if (r.node == nullptr) {
            ImGui::FocusWindow(r.window);
            r.panel->front_request = 0;
            continue;
        }
        ImGuiTabBar* bar = r.node->TabBar;
        if (bar == nullptr || ImGui::TabBarFindTabByID(bar, r.window->TabId) == nullptr) continue;   // added next frame
        // No FocusWindow here: it would clear the active item, and a click in progress would be lost.
        if (bar->SelectedTabId != r.window->TabId) bar->NextSelectedTabId = r.window->TabId;
        else if (frame - r.panel->front_frame >= kHoldFrames) r.panel->front_request = 0;
    }
}

}  // namespace

bool toolbar_button(const char* icon, const char* label, const char* key, ButtonKind kind, bool enabled) {
    char text[96];
    std::snprintf(text, sizeof text, "%s  %s", icon, label);
    if (g_toolbar_icons_only) {
        g_toolbar_hidden_label_w += ImGui::CalcTextSize(text).x - ImGui::CalcTextSize(icon).x;
        std::snprintf(text, sizeof text, "%s##%s", icon, label);
    }
    int colours = 0;
    if (kind == ButtonKind::Toggled) {
        ImGui::PushStyleColor(ImGuiCol_Button, (tok::accent & 0x00FFFFFF) | 0x48000000);
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, (tok::accent & 0x00FFFFFF) | 0x66000000);
        ImGui::PushStyleColor(ImGuiCol_ButtonActive, (tok::accent & 0x00FFFFFF) | 0x80000000);
        colours = 3;
    } else if (kind == ButtonKind::Primary) {
        ImGui::PushStyleColor(ImGuiCol_Button, tok::accent);
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, tok::accent_hover);
        ImGui::PushStyleColor(ImGuiCol_ButtonActive, tok::accent_pressed);
        ImGui::PushStyleColor(ImGuiCol_Text, tok::bg_base);
        colours = 4;
    } else {
        ImGui::PushStyleColor(ImGuiCol_Button, 0);
        colours = 1;
    }
    ImGui::BeginDisabled(!enabled);
    const bool pressed = ImGui::Button(text);
    ImGui::EndDisabled();
    ImGui::PopStyleColor(colours);
    item_tooltip(key);
    return pressed;
}

void toolbar_divider() {
    ImGui::SameLine();
    const ImVec2 at = ImGui::GetCursorScreenPos();
    const float  h = ImGui::GetFrameHeight();
    ImGui::GetWindowDrawList()->AddLine(ImVec2(at.x, at.y + h * 0.2f), ImVec2(at.x, at.y + h * 0.8f),
                                        tok::border, 1.f);
    ImGui::Dummy(ImVec2(1.f, h));
    ImGui::SameLine();
}

namespace {

void snap_field(const char* id, f32* value, const char* format, f32 speed, f32 lo, f32 hi,
                const char* key) {
    ImGui::SameLine();
    ImGui::SetNextItemWidth(px(64));
    ImGui::DragFloat(id, value, speed, lo, hi, format, ImGuiSliderFlags_AlwaysClamp);
    item_tooltip(key);
}

float toolbar_height() { return px(28) + px(6) * 2.f; }

void draw_toolbar(Shell& s) {
    ImGuiViewport*         vp = ImGui::GetMainViewport();
    const ImGuiWindowFlags flags = ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoSavedSettings
                                   | ImGuiWindowFlags_NoDocking;
    ImGui::PushStyleColor(ImGuiCol_WindowBg, tok::bg_base);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(px(8), px(6)));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.f);
    const bool shown = ImGui::BeginViewportSideBar("##Toolbar", vp, ImGuiDir_Up, toolbar_height(), flags);
    g_toolbar_hidden_label_w = 0.f;
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor();
    if (shown) {
        const float pad_y = std::max((px(28) - ImGui::GetFontSize()) * 0.5f, 0.f);
        ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(px(8), pad_y));
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(px(4), px(4)));
        const bool open = s.session().is_open();

        if (toolbar_button(ICON_LC_UNDO_2, "Undo", "toolbar.undo", ButtonKind::Plain, open)) undo(s);
        ImGui::SameLine();
        if (toolbar_button(ICON_LC_REDO_2, "Redo", "toolbar.redo", ButtonKind::Plain, open)) redo(s);
        toolbar_divider();

        const auto tool = [&](Tool t, const char* icon, const char* label, const char* key) {
            if (toolbar_button(icon, label, key, s.tool == t ? ButtonKind::Toggled : ButtonKind::Plain)) {
                s.tool = t;
            }
        };
        tool(Tool::Move, ICON_LC_MOVE, "Move", "toolbar.move");
        ImGui::SameLine();
        tool(Tool::Rotate, ICON_LC_ROTATE_3D, "Rotate", "toolbar.rotate");
        ImGui::SameLine();
        tool(Tool::Scale, ICON_LC_SCALE_3D, "Scale", "toolbar.scale");
        ImGui::SameLine();
        if (toolbar_button(ICON_LC_TRIANGLE, "Faces", "toolbar.faces",
                           face_mode(s) ? ButtonKind::Toggled : ButtonKind::Plain, open)) {
            toggle_face_mode(s);
        }
        ImGui::SameLine();
        if (toolbar_button(ICON_LC_RULER, "Measure", "toolbar.measure",
                           measure_mode() ? ButtonKind::Toggled : ButtonKind::Plain, open)) {
            toggle_measure_mode(s);
        }
        toolbar_divider();

        if (toolbar_button(s.local_space ? ICON_LC_BOX : ICON_LC_GLOBE, s.local_space ? "Local" : "World",
                           "toolbar.space")) {
            s.local_space = !s.local_space;
        }
        ImGui::SameLine();
        if (toolbar_button(ICON_LC_MAGNET, "Snap", "toolbar.snap",
                           s.snap ? ButtonKind::Toggled : ButtonKind::Plain)) {
            s.snap = !s.snap;
        }
        ImGui::BeginDisabled(!s.snap);
        snap_field("##snap_move", &s.snap_move, "%.2f m", 0.01f, 0.01f, 100.f, "toolbar.snap_move");
        snap_field("##snap_angle", &s.snap_angle, "%.0f\xc2\xb0", 0.5f, 1.f, 90.f, "toolbar.snap_angle");
        snap_field("##snap_scale", &s.snap_scale, "%.2f x", 0.01f, 0.01f, 10.f, "toolbar.snap_scale");
        ImGui::EndDisabled();
        ImGui::SameLine();
        if (toolbar_button(ICON_LC_BOXES, "Volumes", "toolbar.volumes",
                           s.show_volumes ? ButtonKind::Toggled : ButtonKind::Plain)) {
            s.show_volumes = !s.show_volumes;
        }
        ImGui::SameLine();
        if (toolbar_button(ICON_LC_BOX, "Trigger", "toolbar.add_trigger", ButtonKind::Plain, open)) add_trigger_volume(s);
        ImGui::SameLine();
        if (toolbar_button(ICON_LC_MAP_PIN, "Teleport", "toolbar.add_teleport", ButtonKind::Plain, open)) add_teleport(s);
        toolbar_divider();
        collision_toolbar_button(s);
        toolbar_divider();

        if (toolbar_button(ICON_LC_FOCUS, "Frame", "toolbar.frame", ButtonKind::Plain, open)) {
            frame_selection(s);
        }
        ImGui::SameLine();
        if (toolbar_button(in_game_view(s) ? ICON_LC_EYE_OFF : ICON_LC_EYE, view_mode_name(s.settings.view_mode),
                           "toolbar.visibility", in_game_view(s) ? ButtonKind::Toggled : ButtonKind::Plain, open)) {
            ImGui::OpenPopup("##visibility");
        }
        if (ImGui::BeginPopup("##visibility")) {
            draw_visibility_items(s);
            ImGui::EndPopup();
        }

        draw_bake_button(s);
        g_toolbar_icons_only = !draw_play_buttons(s, g_toolbar_hidden_label_w);

        ImGui::PopStyleVar(2);
    }
    ImGui::End();
}


// "412", "12.5k", "1.2M": the new frame's status bar, into a stack buffer.
void format_count(char (&out)[24], u64 value) {
    if (value < 1000) std::snprintf(out, sizeof out, "%llu", static_cast<unsigned long long>(value));
    else if (value < 1000000) std::snprintf(out, sizeof out, "%.1fk", static_cast<double>(value) / 1e3);
    else std::snprintf(out, sizeof out, "%.1fM", static_cast<double>(value) / 1e6);
}

// The game-folder dot: game_folder() runs discovery and returns a path, so it is read again only when Preferences
// (where the folder is set) closes.
bool game_folder_found() {
    static bool known = false, found = false, prefs_were_open = false;
    const bool prefs_open = panel_is_open("Settings");
    if (!known || (prefs_were_open && !prefs_open)) {
        found = !game_folder().empty();
        known = true;
    }
    prefs_were_open = prefs_open;
    return found;
}

float draw_game_status_item(Shell& s, float right_edge) {
    const char* text = game_folder_found() ? ICON_LC_CIRCLE_CHECK " Game" : ICON_LC_CIRCLE_ALERT " Game";
    const float left = right_edge - ImGui::CalcTextSize(text).x;
    ImGui::SameLine(left);
    ImGui::PushStyleColor(ImGuiCol_Text, game_folder_found() ? tok::ok : tok::warn);
    ImGui::TextUnformatted(text);
    ImGui::PopStyleColor();
    if (ImGui::IsItemClicked()) open_preferences(s, PrefSection::Game);
    item_tooltip("status.game_folder");
    return left;
}

std::string with_thousands(u64 value) {
    std::string digits = std::to_string(value);
    for (std::ptrdiff_t at = static_cast<std::ptrdiff_t>(digits.size()) - 3; at > 0; at -= 3) {
        digits.insert(static_cast<std::size_t>(at), ",");
    }
    return digits;
}

void draw_status_bar(Shell& s) {
    ImGuiViewport*         vp = ImGui::GetMainViewport();
    const ImGuiWindowFlags flags = ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoSavedSettings
                                   | ImGuiWindowFlags_NoDocking;
    kit::PushFont(kit::Font::Status);
    const float height = new_frame() ? px(kit::size::status_h) : ImGui::GetFontSize() + px(8) * 2.f;
    ImGui::PushStyleColor(ImGuiCol_WindowBg, tok::bg_base);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding,
                        ImVec2(px(10), new_frame() ? std::max((height - ImGui::GetFontSize()) * 0.5f, 0.f) : px(8)));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.f);
    const bool shown = ImGui::BeginViewportSideBar("##StatusBar", vp, ImGuiDir_Down, height, flags);
    frame_probe().parts |= FrameProbe::StatusBar;
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor();
    if (shown) {
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(px(16), 0.f));
        if (!s.session().is_open()) {
            ImGui::TextColored(to_vec4(tok::text_dim), "%s", ui_text("status.no_level"));
        } else {
            if (has_unsaved_edits(s)) {
                ImGui::TextColored(to_vec4(tok::warn), "%s Unsaved changes", ICON_LC_CIRCLE_DOT);
            } else if (s.session().project_path().empty()) {
                ImGui::TextColored(to_vec4(tok::text_dim), "%s Not saved as a project yet", ICON_LC_CIRCLE);
            } else {
                ImGui::TextColored(to_vec4(tok::ok), "%s Saved", ICON_LC_CIRCLE_CHECK);
            }
            draw_problems_status_item(s);
            if (new_frame()) {
                char triangles[24];
                format_count(triangles, triangles_drawn(s));
                ImGui::SameLine();
                ImGui::TextColored(to_vec4(tok::text_dim), "%zu objects", s.session().document().actors.size());
                ImGui::SameLine();
                ImGui::TextColored(to_vec4(tok::text_dim), "%s triangles", triangles);
                draw_cost_chip(s);
            } else {
                ImGui::SameLine();
                ImGui::TextUnformatted(level_title(s).c_str());
                ImGui::SameLine();
                ImGui::TextColored(to_vec4(tok::text_dim), "%zu objects", s.session().document().actors.size());
                ImGui::SameLine();
                ImGui::TextColored(to_vec4(tok::text_dim), "%s triangles", with_thousands(triangles_drawn(s)).c_str());
                draw_cost_chip(s);
                draw_bake_needed_status_item(s);
            }
            if (s.selected < s.rows.size()) {
                ImGui::SameLine();
                ImGui::TextColored(to_vec4(tok::text_dim), "Selected: %s", s.rows[s.selected].label.c_str());
            }
            if (new_frame()) draw_lighting_status_chip(s);
        }
        char right[64];
        std::snprintf(right, sizeof right, "%.1f ms", s.frame_ms);
        const float ms_left = ImGui::GetWindowContentRegionMax().x - ImGui::CalcTextSize(right).x;
        const float toolchain_left = draw_toolchain_status_item(ms_left - px(16));
        draw_proof_census_status_item(s, toolchain_left - px(16));
        if (new_frame()) {
            // The census item draws nothing while it has no result; then the last item is the toolchain's.
            const float census_left = std::min(ImGui::GetItemRectMin().x - ImGui::GetWindowPos().x, toolchain_left);
            const float game_left = draw_game_status_item(s, census_left - px(16));
            const char* health = "Health:";
            ImGui::SameLine(game_left - px(8) - ImGui::CalcTextSize(health).x);
            ImGui::TextColored(to_vec4(tok::text_disabled), "%s", health);
        }
        ImGui::SameLine(ms_left);
        ImGui::TextColored(to_vec4(tok::text_disabled), "%s", right);
        ImGui::PopStyleVar();
    }
    ImGui::End();
    kit::PopFont();
}


void build_default_layout(ImGuiID dockspace, ImVec2 size) {
    ImGui::DockBuilderRemoveNode(dockspace);
    ImGui::DockBuilderAddNode(dockspace, ImGuiDockNodeFlags_DockSpace);
    ImGui::DockBuilderSetNodeSize(dockspace, size);

    ImGuiID centre = dockspace;
    const ImGuiID left = ImGui::DockBuilderSplitNode(centre, ImGuiDir_Left, 0.18f, nullptr, &centre);
    ImGuiID       right = ImGui::DockBuilderSplitNode(centre, ImGuiDir_Right, 0.26f, nullptr, &centre);
    const ImGuiID right_lower = ImGui::DockBuilderSplitNode(right, ImGuiDir_Down, 0.42f, nullptr, &right);
    const ImGuiID bottom = ImGui::DockBuilderSplitNode(centre, ImGuiDir_Down, 0.27f, nullptr, &centre);

    for (const Panel& panel : panels()) {
        if (!has_window(panel.spec) || panel.spec.slot == DockSlot::Floating) continue;
        const ImGuiID node = new_frame() && is_drawer_panel(panel.spec.id) ? bottom
                             : panel.spec.slot == DockSlot::Left    ? left
                             : panel.spec.slot == DockSlot::Right  ? right
                             : panel.spec.slot == DockSlot::RightLower ? right_lower
                             : panel.spec.slot == DockSlot::Bottom ? bottom
                                                                   : centre;
        ImGui::DockBuilderDockWindow(panel.window.c_str(), node);
    }
    if (new_frame()) {
        if (ImGuiDockNode* node = ImGui::DockBuilderGetNode(centre)) node->LocalFlags |= ImGuiDockNodeFlags_AutoHideTabBar;
    }
    ImGui::DockBuilderFinish(dockspace);
}

ImGuiID saved_dock_id(const Panel& panel) {
    if (const ImGuiWindow* window = ImGui::FindWindowByName(panel.window.c_str())) return window->DockId;
    const ImGuiWindowSettings* settings = ImGui::FindWindowSettingsByID(ImHashStr(panel.window.c_str()));
    return settings != nullptr ? settings->DockId : 0;
}

// Where a panel the saved layout has never seen should go: beside a panel of the same slot, wherever
// the user has moved that one; with none, the centre of the dockspace.
ImGuiID slot_node(ImGuiID dockspace, DockSlot slot) {
    for (const Panel& sibling : panels()) {
        if (sibling.spec.slot != slot) continue;
        const ImGuiID id = saved_dock_id(sibling);
        if (id != 0 && ImGui::DockBuilderGetNode(id) != nullptr) return id;
    }
    const ImGuiDockNode* central = ImGui::DockBuilderGetCentralNode(dockspace);
    return central != nullptr ? central->ID : dockspace;
}

void draw_panel(Shell& s, Panel& panel, ImGuiID dockspace) {
    const char* name = panel.window.c_str();
    if (ImGui::FindWindowByName(name) == nullptr && ImGui::FindWindowSettingsByID(ImHashStr(name)) == nullptr) {
        if (panel.spec.slot == DockSlot::Floating) {
            const ImGuiViewport* vp = ImGui::GetMainViewport();
            ImGui::SetNextWindowPos(vp->GetCenter(), ImGuiCond_FirstUseEver, ImVec2(0.5f, 0.5f));
            ImGui::SetNextWindowSize(ImVec2(vp->WorkSize.x * 0.5f, vp->WorkSize.y * 0.6f), ImGuiCond_FirstUseEver);
        } else {
            ImGui::SetNextWindowDockID(slot_node(dockspace, panel.spec.slot));
        }
    }
    if (!g_float_next.empty() && g_float_next == panel.spec.id) {
        const ImGuiViewport* vp = ImGui::GetMainViewport();
        ImGui::SetNextWindowDockID(0, ImGuiCond_Always);
        ImGui::SetNextWindowPos(vp->GetCenter(), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
        ImGui::SetNextWindowSize(ImVec2(vp->WorkSize.x * 0.5f, vp->WorkSize.y * 0.6f), ImGuiCond_Always);
        g_float_next.clear();
    }
    if (panel.spec.edge_to_edge) ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
    const bool shown = ImGui::Begin(name, &panel.open, panel.spec.flags);
    if (panel.spec.edge_to_edge) ImGui::PopStyleVar();
    if (shown) draw_panel_contents(s, panel.spec);
    ImGui::End();
}

void report_duplicate_panels(Shell& s) {
    std::vector<std::string>& duplicates = registry().duplicates;
    for (const std::string& id : duplicates) {
        log(s, LogLevel::Error, "Two panels are registered as \"" + id + "\"; only the first is shown.");
    }
    duplicates.clear();
}

}  // namespace

std::string panel_window_title(std::string_view icon, std::string_view label, std::string_view id) {
    std::string title;
    title.reserve(icon.size() + label.size() + id.size() + 5);
    title.append(icon).append("  ").append(label).append("###").append(id);
    return title;
}

std::string_view panel_id(std::string_view window_title) {
    const std::size_t marker = window_title.find("###");
    return marker == std::string_view::npos ? std::string_view{} : window_title.substr(marker + 3);
}

void register_panel(const PanelSpec& spec) {
    PanelRegistry& r = registry();
    const auto same_id = [&](const Panel& panel) { return std::string_view(panel.spec.id) == spec.id; };
    if (std::any_of(r.panels.begin(), r.panels.end(), same_id)) {
        r.duplicates.emplace_back(spec.id);
        return;
    }
    Panel panel{spec, panel_window_title(spec.icon, spec.title, spec.id), !spec.starts_closed};
    apply_mode_preset(panel);
    r.panels.push_back(std::move(panel));
    r.sorted = false;
}

std::vector<PanelToggle> panel_toggles() {
    std::vector<PanelToggle> toggles;
    for (Panel& panel : panels()) {
        if (has_window(panel.spec)) toggles.push_back({panel.window.c_str(), &panel.open});
    }
    return toggles;
}

namespace {

// Guided docks Getting started in every mode; Standard leaves it on demand (§4.1 density).
void apply_density(Shell& s) {
    static bool known = false;
    static PanelLayout applied{};
    if (known && applied == s.settings.layout) return;
    const bool guided = s.settings.layout == PanelLayout::Simple;
    set_panel_modes("GettingStarted", guided ? kAllModes : 0, 0);
    if (known && guided) set_panel_open("GettingStarted", true);
    known = true;
    applied = s.settings.layout;
}

void open_mode_defaults(Shell& s) {
    for (Panel& panel : panels()) panel.open = false;
    s.settings.mode_open[static_cast<std::size_t>(s.settings.ui_mode)].clear();
    set_ui_mode(s, s.settings.ui_mode);
    if (s.settings.layout == PanelLayout::Simple) set_panel_open("GettingStarted", true);
}

void draw_chrome(Shell& s) {
    const auto start = std::chrono::steady_clock::now();
    if (g_count_chrome_allocations) alloc_count_begin();
    { StageTimer t{"draw_top_bar"}; draw_top_bar(s); }
    if (s.session().is_open()) {
        { StageTimer t{"draw_mode_toolbar"}; draw_mode_toolbar(s); }
        { StageTimer t{"draw_status_bar"}; draw_status_bar(s); }
        { StageTimer t{"draw_drawer_strip"}; draw_drawer_strip(s); }
    }
    g_chrome_cost.allocations = g_count_chrome_allocations ? alloc_count_end() : 0;
    g_chrome_cost.ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
}

// No level open: the Home page fills the work area and the dockspace is only kept alive.
void draw_home_page(Shell& s) {
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(vp->WorkPos);
    ImGui::SetNextWindowSize(vp->WorkSize);
    const ImGuiWindowFlags flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoDocking | ImGuiWindowFlags_NoSavedSettings
                                   | ImGuiWindowFlags_NoBringToFrontOnFocus | ImGuiWindowFlags_NoMove;
    if (ImGui::Begin("##Home", nullptr, flags)) draw_home(s);
    frame_probe().parts |= FrameProbe::Home;
    ImGui::End();
}

bool docked(const Panel& panel) {
    const ImGuiWindow* window = ImGui::FindWindowByName(panel.window.c_str());
    return window != nullptr && window->DockId != 0;
}

}  // namespace

namespace {

void draw_docked_layout(Shell&);

}  // namespace

void poll_android_tools_requests();   // ndk_fix.cpp

namespace {

// Pages belong to the map they were opened on.
void close_pages_of_another_map(Shell& s) {
    static u64 generation = 0;
    if (std::exchange(generation, s.session().generation()) != s.session().generation()) close_all_workspaces(s);
}

void draw_new_layout(Shell& s) {
    if (std::exchange(s.reset_layout, false)) reset_layout();
    close_pages_of_another_map(s);
    follow_asked_home(s);
    open_asked_game_file(s);
    { StageTimer t{"draw_menu_windows"}; draw_menu_windows(s); }
    { StageTimer t{"draw_project_windows"}; draw_project_windows(s); }
    tick_game_setup(s);
    if (ui::take_toolchain_install_request()) offer_script_tools(s);
    tick_import(s);
    tick_play(s);
    tick_export(s);
    tick_map_cost(s);
    poll_headset_job();
    poll_android_tools_requests();
    follow_view_banner(s);
    // The map's view sets these again when it is drawn this frame.
    s.viewport.visible = false;
    { StageTimer t{"draw_layout"}; draw_layout(s, {draw_title_row, draw_map_view, draw_status_row}); }
}

}  // namespace

void draw_shell(Shell& s) {
    { StageTimer t{"report_duplicate_panels"}; report_duplicate_panels(s); }
    { StageTimer t{"tick_bake"}; tick_bake(s); }
    { StageTimer t{"tick_store_carries"}; tick_store_carries(s); }
    { StageTimer t{"tick_material_editor"}; tick_material_editor(s); }
    { StageTimer t{"tick_layers"}; tick_layers(s); }
    { StageTimer t{"handle_shortcuts"}; handle_shortcuts(s); }
    if (new_layout()) draw_new_layout(s);
    else draw_docked_layout(s);
    if (!s.viewport.visible) s.viewport.flying = false;
    draw_import_dialog(s);
    { StageTimer t{"draw_command_palette"}; draw_command_palette(s); }
    { StageTimer t{"draw_add_popup"}; draw_add_popup(s); }
    { StageTimer t{"draw_toasts"}; draw_toasts(s); }
    { StageTimer t{"draw_close_after_carry"}; draw_close_after_carry(s); }
    { StageTimer t{"run_late_drop"}; run_late_drop(s); }
    { StageTimer t{"run_late_commands"}; run_late_commands(s); }
    { StageTimer t{"tick_edit_queue"}; tick_edit_queue(s); }
    { StageTimer t{"tick_assets_panel"}; tick_assets_panel(s); }
    { StageTimer t{"tick_texture_import"}; ui::inspect::media::tick_texture_import(s.controller); }
    { StageTimer t{"tick_content"}; tick_content(s); }
    follow_home(s);
    follow_preferences(s);
}

namespace {

void draw_docked_layout(Shell& s) {
    const bool frame = new_frame();
    const bool home = frame && !s.session().is_open();
    if (frame) {
        apply_density(s);
        { StageTimer t{"draw_menu_windows"}; draw_menu_windows(s); }
    } else {
        StageTimer t{"draw_menu_bar"};
        draw_menu_bar(s);
    }
    { StageTimer t{"draw_project_windows"}; draw_project_windows(s); }
    { StageTimer t{"draw_first_run"}; draw_first_run(s); }
    if (frame) {
        draw_chrome(s);
    } else {
        { StageTimer t{"draw_toolbar"}; draw_toolbar(s); }
        { StageTimer t{"draw_status_bar"}; draw_status_bar(s); }
    }

    const ImGuiID  dockspace = ImHashStr("EditorDockspace");
    ImGuiViewport* vp = ImGui::GetMainViewport();
    // The Graph panel shares the viewport's dock and the dock fronts it; a hidden viewport draws nothing.
    static int         focus_viewport_frames = 0;
    static std::string focus_after_build;
    if (s.reset_layout || ImGui::DockBuilderGetNode(dockspace) == nullptr) {
        // An agent op, a startup action or a selftest can open a panel before the first frame builds the dock; the
        // default layout must not close it. A Reset Layout on a built dock starts clean.
        const bool                     first_build = ImGui::DockBuilderGetNode(dockspace) == nullptr;
        const std::vector<std::string> asked = first_build ? panels_asked_forward() : std::vector<std::string>{};
        if (frame) open_mode_defaults(s);
        else open_default_panels(s.settings.layout);
        for (const std::string& id : asked) show_panel(id);
        build_default_layout(dockspace, vp->WorkSize);
        s.reset_layout = false;
        focus_viewport_frames = 2;   // the dock's tab bar exists only after the first frame draws it
        // A panel asked for before the build keeps the focus: a focused Viewport takes its shared tab back once the
        // front request ends, and the panel the user asked for disappears under it.
        focus_after_build = "###" + (asked.empty() ? std::string("Viewport") : asked.back());
    }
    ImGui::DockSpaceOverViewport(dockspace, vp, home ? ImGuiDockNodeFlags_KeepAliveOnly : ImGuiDockNodeFlags_None);
    if (home) draw_home_page(s);

    // The viewport body sets these again when its window is visible this frame.
    s.viewport.visible = false;
    for (Panel& panel : panels()) {
        if (!panel.open || !has_window(panel.spec) || (panel.spec.shown_when != nullptr && !panel.spec.shown_when(s))) continue;
        if (frame && panel.new_frame_shown_when != nullptr && !panel.new_frame_shown_when(s)) continue;
        if (home && docked(panel) && g_float_next != panel.spec.id) continue;
        StageTimer t{panel.spec.id};
        draw_panel(s, panel, dockspace);
    }
    if (focus_viewport_frames > 0 && !home) {
        --focus_viewport_frames;
        ImGui::SetWindowFocus(focus_after_build.c_str());
    }
    bring_requested_tabs_forward();
}

}  // namespace

void show_panel(std::string_view id) {
    if (new_layout()) {   // no old panel opens beside the new layout
        if (!ask_new_home(id)) std::fprintf(stderr, "show_panel: %.*s has no place in the new layout\n", static_cast<int>(id.size()), id.data());
        return;
    }
    for (Panel& panel : panels()) {
        if (id != panel.spec.id) continue;
        if (const char* target = alias_target(panel.spec)) {
            g_alias_target = target;
            g_alias_tab    = panel.spec.alias_tab;
            show_panel(target);
            return;
        }
        panel.open = true;
        ImGui::SetWindowFocus(panel.window.c_str());
        panel.front_request = ++g_front_sequence;
        panel.front_frame = ImGui::GetFrameCount();
        g_front_pending = true;
    }
}

void set_panel_open(std::string_view id, bool open) {
    if (new_layout()) return;
    for (Panel& panel : panels()) {
        if (id != panel.spec.id) continue;
        if (const char* target = alias_target(panel.spec)) {
            set_panel_open(target, open);
            return;
        }
        panel.open = open;
        if (!open) panel.front_request = 0;
    }
}

void show_panel_floating(std::string_view id) {
    g_float_next = id;
    show_panel(id);
}

bool panel_tab_showing(std::string_view id) {
    for (const Panel& panel : panels()) {
        if (id != panel.spec.id) continue;
        if (const char* target = alias_target(panel.spec)) return panel_tab_showing(target);
        if (!panel.open) return false;
        const ImGuiWindow* window = ImGui::FindWindowByName(panel.window.c_str());
        if (window == nullptr) return false;
        return window->DockId != 0 ? window->DockTabIsVisible : window->WasActive;
    }
    return false;
}

void set_panel_modes(std::string_view id, ModeMask modes, ModeMask focus_in) {
    for (Panel& panel : panels()) {
        if (id != panel.spec.id) continue;
        panel.spec.modes = modes;
        panel.spec.focus_in = focus_in;
    }
}

std::vector<const PanelSpec*> registered_panels() {
    std::vector<const PanelSpec*> specs;
    specs.reserve(panels().size());
    for (const Panel& panel : panels()) specs.push_back(&panel.spec);
    return specs;
}

int take_alias_tab(std::string_view id) {
    if (g_alias_tab < 0 || id != g_alias_target) return -1;
    return std::exchange(g_alias_tab, -1);
}

bool panel_is_open(std::string_view id) {
    for (const Panel& panel : panels()) {
        if (id != panel.spec.id) continue;
        if (const char* target = alias_target(panel.spec)) return panel_is_open(target);
        return panel.open;
    }
    return false;
}

void open_default_panels(PanelLayout layout) {
    static constexpr std::string_view kSimple[] = {"Viewport", "Hierarchy", "Inspector", "GettingStarted", "Issues"};
    for (Panel& panel : panels()) {
        const bool in_layout = layout == PanelLayout::Full || std::ranges::find(kSimple, std::string_view(panel.spec.id)) != std::end(kSimple);
        panel.open = !panel.spec.starts_closed && in_layout;
    }
}

void set_panel_layout(Shell& s, PanelLayout layout) {
    s.settings.layout       = layout;
    s.settings.layout_saved = true;
    s.reset_layout          = true;
}

}  // namespace echo::shell
