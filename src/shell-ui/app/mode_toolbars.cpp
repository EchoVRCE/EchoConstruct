#include <cstdio>

#include <imgui_internal.h>

#include "bake_ui.hpp"
#include "collision_overlay_ui.hpp"
#include "commands.hpp"
#include "dock_layout.hpp"
#include "lighting_hooks.hpp"
#include "panels.hpp"
#include "polish_probe.hpp"
#include "shell.hpp"
#include "ui_frame_probe.hpp"
#include "ui_kit.hpp"
#include "kit_imgui.hpp"
#include "ui_mode.hpp"
#include "viewport_tools.hpp"

namespace echo::shell {
namespace {

FrameProbe g_probe;
polish_probe::BuildTools g_build_probe;
bool g_build_tools_drawn = false;   // this toolbar's tools include the Build tools, so Collision view follows them

}  // namespace

bool ModeToolButton(const char* label, const char* icon, const char* tip_key, kit::Tool kind, const char* disabled_reason) {
    char hidden[64];
    const char* shown = label;
    if (g_probe.icons_only_mutant) {
        std::snprintf(hidden, sizeof hidden, "##%s", label);
        shown = hidden;
    }
    const bool pressed = kit::ToolButton(ui::shown_text(shown), ui::shown_text(icon), ui::shown_text(tip_key), kind, ui::shown_text(disabled_reason));
    if (ImGui::GetItemID() == ImGui::GetID(shown) && ImGui::IsItemVisible()) {
        ++g_probe.tools_drawn;
        if (ImGui::GetItemRectSize().x + 0.5f < ImGui::CalcTextSize(label).x) ++g_probe.tools_cut;
    }
    return pressed;
}

void draw_history_tools(Shell& s, const char* no_level) {
    if (ModeToolButton("Undo", ICON_LC_UNDO_2, "toolbar.undo", kit::Tool::Plain, command_off_reason(s, Command::Undo, no_level))) undo(s);
    if (ModeToolButton("Redo", ICON_LC_REDO_2, "toolbar.redo", kit::Tool::Plain, command_off_reason(s, Command::Redo, no_level))) redo(s);
}

namespace {

kit::Tool on_if(bool on) { return on ? kit::Tool::On : kit::Tool::Plain; }

void draw_snap_menu(Shell& s) {
    char chip[48];
    std::snprintf(chip, sizeof chip, "%.2f m \xc2\xb7 %.0f\xc2\xb0 \xc2\xb7 %.0f%%", s.snap_move, s.snap_angle, s.snap_scale * 100.f);
    if (!kit::BeginToolMenu("Snap", ICON_LC_MAGNET, ui::shown_text(s.snap ? chip : ui_text("toolbar.snap_off")))) return;
    kit::Toggle("Snap to grid", &s.snap);
    kit::BeginDisabled(!s.snap, "why.snap.off");
    ImGui::SetNextItemWidth(px(120));
    kit::DragFloat(kit::label("Move##snap_move"), &s.snap_move, 0.01f, 0.01f, 100.f, "%.2f m", ImGuiSliderFlags_AlwaysClamp);
    item_tooltip("toolbar.snap_move");
    ImGui::SetNextItemWidth(px(120));
    kit::DragFloat(kit::label("Rotate##snap_angle"), &s.snap_angle, 0.5f, 1.f, 90.f, "%.0f\xc2\xb0", ImGuiSliderFlags_AlwaysClamp);
    item_tooltip("toolbar.snap_angle");
    ImGui::SetNextItemWidth(px(120));
    kit::DragFloat(kit::label("Scale##snap_scale"), &s.snap_scale, 0.01f, 0.01f, 10.f, "%.2f x", ImGuiSliderFlags_AlwaysClamp);
    item_tooltip("toolbar.snap_scale");
    kit::EndDisabled();
    kit::EndToolMenu();
}

void draw_view_mode_menu(Shell& s) {
    if (!kit::BeginToolMenu(ui::shown_text(view_mode_name(s.settings.view_mode)), in_game_view(s) ? ICON_LC_EYE_OFF : ICON_LC_EYE)) return;
    draw_visibility_items(s);
    ImGui::Separator();
    kit::Toggle("Show volumes", &s.show_volumes);
    kit::EndToolMenu();
}

// Enabled while anything is selected; the click re-checks what Edit > Duplicate and Delete check (locked objects).
void draw_selection_tools(Shell& s, const char* no_level) {
    const ui::Selection& selection = s.controller.selection();
    const bool  nothing = selection.empty() && selection.lights().empty() && !selection.scene_object();
    const char* reason = no_level != nullptr ? no_level : nothing ? ui_text("toolbar.no_selection") : nullptr;
    if (ModeToolButton("Duplicate", command_info(Command::Duplicate).icon, "menu.edit.duplicate", kit::Tool::Plain,
                       command_off_reason(s, Command::Duplicate, reason))
        && command_enabled(s, Command::Duplicate))
        run_command(s, Command::Duplicate);
    if (ModeToolButton("Delete", command_info(Command::Delete).icon, "menu.edit.delete", kit::Tool::Plain,
                       command_off_reason(s, Command::Delete, reason))
        && command_enabled(s, Command::Delete))
        run_command(s, Command::Delete);
    g_build_probe.duplicate = g_build_probe.del = true;
}

void draw_build_tools(Shell& s) {
    const char* no_level = s.session().is_open() ? nullptr : ui_text("topbar.no_level");
    g_build_tools_drawn = true;
    draw_history_tools(s, no_level);
    kit::ToolDivider();
    draw_selection_tools(s, no_level);
    kit::ToolDivider();
    if (ModeToolButton("Move", ICON_LC_MOVE, "toolbar.move", on_if(s.tool == Tool::Move))) s.tool = Tool::Move;
    if (ModeToolButton("Rotate", ICON_LC_ROTATE_3D, "toolbar.rotate", on_if(s.tool == Tool::Rotate))) s.tool = Tool::Rotate;
    if (ModeToolButton("Scale", ICON_LC_SCALE_3D, "toolbar.scale", on_if(s.tool == Tool::Scale))) s.tool = Tool::Scale;
    if (ModeToolButton("Local", ICON_LC_BOX, "toolbar.space", on_if(s.local_space))) s.local_space = true;
    if (ModeToolButton("World", ICON_LC_GLOBE, "toolbar.space", on_if(!s.local_space))) s.local_space = false;
    draw_snap_menu(s);
    kit::ToolDivider();
    if (ModeToolButton("Faces", ICON_LC_TRIANGLE, "toolbar.faces", on_if(face_mode(s)), command_off_reason(s, Command::FaceMode, no_level)))
        toggle_face_mode(s);
    if (ModeToolButton("Measure", ICON_LC_RULER, "toolbar.measure", on_if(measure_mode()), no_level)) toggle_measure_mode(s);
    kit::ToolDivider();
    if (ModeToolButton("Frame", ICON_LC_FOCUS, "toolbar.frame", kit::Tool::Plain, command_off_reason(s, Command::FrameSelection, no_level)))
        frame_selection(s);
    draw_view_mode_menu(s);
}

void draw_screens_tools(Shell& s) {
    const char* no_level = s.session().is_open() ? nullptr : ui_text("topbar.no_level");
    draw_history_tools(s, no_level);
    kit::ToolDivider();
    if (kit::BeginToolMenu("Add to screens", ICON_LC_PLUS)) {
        draw_screen_add_items(s);
        kit::EndToolMenu();
    }
}

// A mode whose packet has not registered a toolbar shows the Build tools, so nothing the classic toolbar offers is
// out of reach.
void draw_tools(Shell& s) {
    if (const ModeToolbar registered = mode_toolbar(ui_mode(s))) registered(s);
    else draw_build_tools(s);
}

// Tools that are classic widgets, not kit tools: drawn once, after the kit tools, never in the More popup.
void draw_classic_tools(Shell& s) {
    const UiMode mode = ui_mode(s);
    if (g_build_tools_drawn && !polish_probe::g_mutant_no_collision_tool) {
        collision_toolbar_button(s);
        g_build_probe.collision = true;
    }
    if (mode_toolbar(mode) == nullptr && mode == UiMode::Light) draw_bake_button(s);
}

// Fewer panels docks Getting started in every mode (the Guided density); All panels leaves it on demand.
void draw_panels_menu(Shell& s) {
    if (!kit::BeginToolMenu("Panels", ICON_LC_PANELS_TOP_LEFT)) return;
    if (kit::MenuItem(kit::label("Fewer panels"), nullptr, s.settings.layout == PanelLayout::Simple)) set_panel_layout(s, PanelLayout::Simple);
    item_tooltip("toolbar.panels_fewer");
    if (kit::MenuItem(kit::label("All panels"), nullptr, s.settings.layout == PanelLayout::Full)) set_panel_layout(s, PanelLayout::Full);
    item_tooltip("toolbar.panels_all");
    ImGui::Separator();
    for (const PanelToggle& toggle : panel_toggles()) kit::MenuItem(kit::label(toggle.title), nullptr, toggle.open);
    kit::EndToolMenu();
}

// Lights are placed and moved with the Build tools; the Light & Bake controls follow them.
void draw_light_tools(Shell& s) {
    draw_build_tools(s);
    kit::ToolDivider();
    draw_light_toolbar(s);
}

const ModeToolbarRegistration kBuildToolbar{UiMode::Build, draw_build_tools};
const ModeToolbarRegistration kLightToolbar{UiMode::Light, draw_light_tools};
const ModeToolbarRegistration kScreensToolbar{UiMode::Screens, draw_screens_tools};

}  // namespace

FrameProbe& frame_probe() { return g_probe; }

void draw_mode_toolbar(Shell& s) {
    ImGuiViewport*         vp = ImGui::GetMainViewport();
    const ImGuiWindowFlags flags = ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoDocking;
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.f, 0.f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.f);
    const bool shown = ImGui::BeginViewportSideBar("##ModeToolbar", vp, ImGuiDir_Up, px(kit::size::toolbar_h), flags);
    ImGui::PopStyleVar(2);
    g_probe.parts |= FrameProbe::ModeToolbar;
    if (shown) {
        g_probe.tools_drawn = 0;
        g_probe.tools_cut = 0;
        g_build_probe = {};
        g_build_tools_drawn = false;
        kit::BeginToolbar("##mode_tools");
        draw_tools(s);
        draw_classic_tools(s);
        kit::ToolSpring();
        draw_panels_menu(s);
        kit::EndToolbar();
        // The More popup redraws the tools; its window's ID stack differs, so the toolbar's own scope is restored.
        const ImGuiID scope = ImGui::GetCurrentWindow()->IDStack.back();
        if (kit::BeginToolbarMore("##mode_tools")) {
            ImGui::PushOverrideID(scope);
            kit::BeginToolbar("##mode_tools");
            draw_tools(s);
            kit::EndToolbar();
            ImGui::PopID();
            kit::EndToolbarMore();
        }
    }
    ImGui::End();
}

}  // namespace echo::shell
