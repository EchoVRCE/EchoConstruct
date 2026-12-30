#include <array>
#include <span>
#include <string_view>

#include <imgui_internal.h>

#include "commands.hpp"
#include "dock_layout.hpp"
#include "panels.hpp"
#include "theme.hpp"
#include "ui_frame_probe.hpp"
#include "ui_kit.hpp"
#include "ui_mode.hpp"
#include "validation_panel.hpp"

namespace echo::shell {
namespace {

constexpr std::array<std::string_view, 3> kSceneDrawer{"Content", "Issues", "Console"};
constexpr std::array<std::string_view, 4> kScriptDrawer{"stock_scripts", "event_xref", "FileEditor", "Console"};

std::span<const std::string_view> drawer_tabs(UiMode mode) {
    if (mode == UiMode::Script) return kScriptDrawer;
    return kSceneDrawer;
}

bool drawer_open(std::span<const std::string_view> tabs) {
    for (const std::string_view id : tabs) {
        if (panel_is_open(id)) return true;
    }
    return false;
}

void close_drawer(std::span<const std::string_view> tabs) {
    for (const std::string_view id : tabs) set_panel_open(id, false);
}

// A strip tab opens and fronts its panel; clicking the tab that already shows closes the drawer.
void tab(Shell& s, bool pressed, std::string_view id, std::span<const std::string_view> tabs) {
    if (!pressed) return;
    if (panel_tab_showing(id)) close_drawer(tabs);
    else show_panel(id);
    s.settings.drawer_open[static_cast<std::size_t>(ui_mode(s))] = drawer_open(tabs);
}

int problems_badge(Shell& s) {
    FrameProbe& probe = frame_probe();
    probe.problems_badge = probe.no_badge_mutant ? 0 : static_cast<int>(problems_blocking(s));
    return probe.problems_badge;
}

void draw_tabs(Shell& s, UiMode mode, std::span<const std::string_view> tabs) {
    kit::BeginSegmented("##drawer_tabs");
    if (mode == UiMode::Script) {
        tab(s, kit::SegmentButton("Level scripts", panel_tab_showing("stock_scripts")), "stock_scripts", tabs);
        tab(s, kit::SegmentButton("Event links", panel_tab_showing("event_xref")), "event_xref", tabs);
        if (drawer_offers_file_editor(s)) tab(s, kit::SegmentButton("File Editor", panel_tab_showing("FileEditor")), "FileEditor", tabs);
    } else {
        tab(s, kit::SegmentButton("Library", panel_tab_showing("Content")), "Content", tabs);
        tab(s, kit::SegmentButton("Problems", panel_tab_showing("Issues"), nullptr, problems_badge(s)), "Issues", tabs);
    }
    tab(s, kit::SegmentButton("Log", panel_tab_showing("Console")), "Console", tabs);
    frame_probe().log_tab = ImRect(ImGui::GetItemRectMin(), ImGui::GetItemRectMax());
    kit::EndSegmented();
}

}  // namespace

// UX-16: File Editor writes raw game files, so a beginner's Script drawer leaves it out. A tab already showing stays
// until closed; View still lists the panel.
bool drawer_offers_file_editor(const Shell& s) {
    if (menus6_mutant("file-editor-default")) return true;
    return s.settings.show_advanced_everywhere || panel_tab_showing("FileEditor");
}

bool is_drawer_panel(std::string_view id) {
    for (const std::string_view tab_id : kSceneDrawer) {
        if (tab_id == id) return true;
    }
    for (const std::string_view tab_id : kScriptDrawer) {
        if (tab_id == id) return true;
    }
    return false;
}

void draw_drawer_strip(Shell& s) {
    ImGuiViewport*         vp = ImGui::GetMainViewport();
    const ImGuiWindowFlags flags = ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoDocking;
    const float            height = px(kit::size::drawer_strip_h);
    ImGui::PushStyleColor(ImGuiCol_WindowBg, tok::bg_toolbar);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(px(10), (height - px(kit::size::button_sm_h)) * 0.5f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.f);
    const bool shown = ImGui::BeginViewportSideBar("##DrawerStrip", vp, ImGuiDir_Down, height, flags);
    frame_probe().parts |= FrameProbe::DrawerStrip;
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor();
    if (shown) {
        const UiMode mode = ui_mode(s);
        const std::span<const std::string_view> tabs = drawer_tabs(mode);
        draw_tabs(s, mode, tabs);
        const bool open = drawer_open(tabs);
        const float right_x = ImGui::GetWindowContentRegionMax().x;
        if (mode == UiMode::Script) draw_toolchain_status_item(right_x - ImGui::CalcTextSize(ICON_LC_CHEVRON_DOWN "  Close drawer").x - px(40));
        const char* toggle = open ? ICON_LC_CHEVRON_DOWN "  Close drawer" : ICON_LC_CHEVRON_UP "  Open drawer";
        ImGui::SameLine(right_x - ImGui::CalcTextSize(toggle).x - ImGui::GetStyle().FramePadding.x * 2.f);
        bool pressed = false;
        if (open) pressed = kit::Button("Close drawer", kit::Kind::Tertiary, kit::Size::Sm, "drawer.toggle");
        else pressed = kit::Button("Open drawer", kit::Kind::Tertiary, kit::Size::Sm, "drawer.toggle");
        if (pressed) {
            if (open) close_drawer(tabs);
            else show_panel(tabs.front());
            s.settings.drawer_open[static_cast<std::size_t>(mode)] = !open;
        }
    }
    ImGui::End();
}

}  // namespace echo::shell
