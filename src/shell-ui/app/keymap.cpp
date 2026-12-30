#include <array>
#include <string>
#include <utility>
#include <vector>

#include "command_hooks.hpp"
#include "commands.hpp"
#include "user_intent.hpp"
#include "graph_panel.hpp"
#include "keymap_user.hpp"
#include "new_layout.hpp"
#include "page_work.hpp"
#include "scene_presets.hpp"
#include <ui/inspect_setup.hpp>
#include <ui/shell_layout.hpp>
#include "theme.hpp"
#include "ui_mode.hpp"
#include "viewport_tools.hpp"

namespace echo::shell {
namespace {

constexpr ImGuiKeyChord kCtrl = ImGuiMod_Ctrl;
constexpr ImGuiKeyChord kShift = ImGuiMod_Shift;
constexpr ImGuiKeyChord kAlt = ImGuiMod_Alt;

// Unity and Unreal agree on these; where they differ (Deselect, Play) the Unreal key is used.
constexpr std::array kCommands{
    CommandInfo{Command::NewFromTemplate, "New Map...", ICON_LC_FILE_PLUS, "menu.file.new_template", "Ctrl+N", kCtrl | ImGuiKey_N},
    CommandInfo{Command::OpenProject, "Open Project...", ICON_LC_FOLDER_OPEN, "menu.file.open_project", "Ctrl+O", kCtrl | ImGuiKey_O},
    CommandInfo{Command::Save, "Save", ICON_LC_SAVE, "menu.file.save", "Ctrl+S", kCtrl | ImGuiKey_S},
    CommandInfo{Command::SaveAs, "Save As...", ICON_LC_SAVE, "menu.file.save_as", "Ctrl+Shift+S", kCtrl | kShift | ImGuiKey_S},
    CommandInfo{Command::Export, "Export...", ICON_LC_PACKAGE, "menu.file.export", "Ctrl+E", kCtrl | ImGuiKey_E},
    CommandInfo{Command::Play, "Play", ICON_LC_PLAY, "menu.file.play", "Ctrl+P", kCtrl | ImGuiKey_P},
    CommandInfo{Command::Exit, "Exit", ICON_LC_LOG_OUT, "menu.file.exit", "Alt+F4", 0},   // Windows sends WM_CLOSE
    CommandInfo{Command::Undo, "Undo", ICON_LC_UNDO_2, "menu.edit.undo", "Ctrl+Z", kCtrl | ImGuiKey_Z},
    CommandInfo{Command::Redo, "Redo", ICON_LC_REDO_2, "menu.edit.redo", "Ctrl+Y", kCtrl | ImGuiKey_Y, kCtrl | kShift | ImGuiKey_Z},
    CommandInfo{Command::Cut, "Cut", ICON_LC_SCISSORS, "menu.edit.cut", "Ctrl+X", kCtrl | ImGuiKey_X},
    CommandInfo{Command::Copy, "Copy", ICON_LC_CLIPBOARD, "menu.edit.copy", "Ctrl+C", kCtrl | ImGuiKey_C},
    CommandInfo{Command::Paste, "Paste", ICON_LC_CLIPBOARD_PASTE, "menu.edit.paste", "Ctrl+V", kCtrl | ImGuiKey_V},
    CommandInfo{Command::Duplicate, "Duplicate", ICON_LC_COPY, "menu.edit.duplicate", "Ctrl+D", kCtrl | ImGuiKey_D},
    CommandInfo{Command::Delete, "Delete", ICON_LC_TRASH_2, "menu.edit.delete", "Del", ImGuiKey_Delete},
    CommandInfo{Command::SelectAll, "Select All", ICON_LC_BOX_SELECT, "menu.edit.select_all", "Ctrl+A", kCtrl | ImGuiKey_A},
    CommandInfo{Command::Deselect, "Deselect", ICON_LC_SQUARE_DASHED, "menu.edit.deselect", "Esc", ImGuiKey_Escape},
    CommandInfo{Command::FrameSelection, "Frame Selection", ICON_LC_FOCUS, "menu.view.frame", "F", ImGuiKey_F},
    CommandInfo{Command::ShowVolumes, "Show Volumes", ICON_LC_BOX, "menu.view.volumes", "", 0},
    CommandInfo{Command::ResetLayout, "Reset layout", ICON_LC_LAYOUT_DASHBOARD, "menu.view.reset_layout", "", 0},
    CommandInfo{Command::MoveTool, "Move", ICON_LC_MOVE, "toolbar.move", "W", ImGuiKey_W},
    CommandInfo{Command::RotateTool, "Rotate", ICON_LC_ROTATE_3D, "toolbar.rotate", "E", ImGuiKey_E},
    CommandInfo{Command::ScaleTool, "Scale", ICON_LC_SCALE_3D, "toolbar.scale", "R", ImGuiKey_R},
    CommandInfo{Command::Shortcuts, "Help", ICON_LC_CIRCLE_QUESTION_MARK, "menu.help.shortcuts", "F1", ImGuiKey_F1},
    CommandInfo{Command::Setup, "Setup...", ICON_LC_WAND_SPARKLES, "menu.help.setup", "", 0},
    CommandInfo{Command::About, "About EchoConstruct", ICON_LC_INFO, "menu.help.about", "", 0},
    CommandInfo{Command::UserGuide, "User Guide", ICON_LC_BOOK_OPEN, "menu.help.user_guide", "", 0},
    CommandInfo{Command::AddSpawnBlue, "Blue Team", ICON_LC_MAP_PIN, "menu.gameplay.spawn_blue", "", 0},
    CommandInfo{Command::AddSpawnOrange, "Orange Team", ICON_LC_MAP_PIN, "menu.gameplay.spawn_orange", "", 0},
    CommandInfo{Command::AddSpawnSpectator, "Spectators", ICON_LC_MAP_PIN, "menu.gameplay.spawn_spectator", "", 0},
    CommandInfo{Command::AddSpawnSocial, "Social (lobby)", ICON_LC_MAP_PIN, "menu.gameplay.spawn_social", "", 0},
    CommandInfo{Command::AddTriggerVolume, "Add trigger zone", ICON_LC_BOX, "menu.gameplay.trigger_volume", "", 0},
    CommandInfo{Command::AddTeleport, "Add Teleport", ICON_LC_MAP_PIN, "menu.gameplay.teleport", "", 0},
    CommandInfo{Command::BakeLighting, "Finish lighting", ICON_LC_SUN, "menu.file.bake", "Ctrl+Shift+B", kCtrl | kShift | ImGuiKey_B},
    CommandInfo{Command::BakeLightingPreview, "Quick look at the lighting", ICON_LC_SUN, "menu.file.bake_preview", "", 0},
    CommandInfo{Command::FitReflectionProbes, "Place reflection points", ICON_LC_SUN, "menu.file.fit_probes", "", 0},
    CommandInfo{Command::ShowStaleLighting, "Show unfinished lighting", ICON_LC_TRIANGLE_ALERT, "menu.view.stale_lighting", "Ctrl+Shift+H", kCtrl | kShift | ImGuiKey_H},
    CommandInfo{Command::CycleVisibility, "Cycle view mode", ICON_LC_EYE, "menu.view.cycle_visibility", "G", ImGuiKey_G},
    CommandInfo{Command::OpenCommandSearch, "Search commands", ICON_LC_SEARCH, "command.search", "Ctrl+K", kCtrl | ImGuiKey_K},
    CommandInfo{Command::OpenAdd, "Add...", ICON_LC_PLUS, "command.add", "Shift+A", kShift | ImGuiKey_A},
    CommandInfo{Command::ModeBuild, "Go to the map", ICON_LC_HAMMER, "command.mode_build", "Alt+1", kAlt | ImGuiKey_1},
    CommandInfo{Command::ModeLight, "Go to Lighting", ICON_LC_SUN, "command.mode_light", "Alt+2", kAlt | ImGuiKey_2},
    CommandInfo{Command::ModeScript, "Go to Script", ICON_LC_WORKFLOW, "command.mode_script", "Alt+3", kAlt | ImGuiKey_3},
    CommandInfo{Command::ModeScreens, "Go to Screens", ICON_LC_MONITOR, "command.mode_screens", "Alt+4", kAlt | ImGuiKey_4},
    CommandInfo{Command::ModeGamemode, "Go to the game mode", ICON_LC_TROPHY, "command.mode_gamemode", "Alt+5", kAlt | ImGuiKey_5},
    CommandInfo{Command::ModePublish, "Go to Export", ICON_LC_PACKAGE, "command.mode_publish", "Alt+6", kAlt | ImGuiKey_6},
    // Ctrl+1..9 and 1..9 are the camera bookmarks' (viewport_bookmarks.cpp). Alt+digit is free: ImGui has no menu
    // mnemonics, a key pressed while Alt is down cancels its menu-layer toggle, and app_main swallows SC_KEYMENU.
    CommandInfo{Command::OpenPreferences, "Settings...", ICON_LC_SETTINGS, "command.preferences", "", 0},
    CommandInfo{Command::ViewTop, "Top view", ICON_LC_AXIS_3D, "menu.view.top", "Numpad 7", ImGuiKey_Keypad7},
    CommandInfo{Command::ViewFront, "Front view", ICON_LC_AXIS_3D, "menu.view.front", "Numpad 1", ImGuiKey_Keypad1},
    CommandInfo{Command::ViewSide, "Side view", ICON_LC_AXIS_3D, "menu.view.side", "Numpad 3", ImGuiKey_Keypad3},
    CommandInfo{Command::ViewPerspective, "Perspective view", ICON_LC_MOVE_3D, "menu.view.perspective", "Numpad 5", ImGuiKey_Keypad5},
    CommandInfo{Command::HideSelection, "Hide selected", ICON_LC_EYE_OFF, "menu.view.hide", "H", ImGuiKey_H},
    CommandInfo{Command::IsolateSelection, "Hide everything else", ICON_LC_SCAN, "menu.view.isolate", "Shift+H", kShift | ImGuiKey_H},
    CommandInfo{Command::ShowAll, "Show all", ICON_LC_EYE, "menu.view.show_all", "Alt+H", kAlt | ImGuiKey_H},
    CommandInfo{Command::LockSelection, "Lock selected", ICON_LC_LOCK, "menu.view.lock", "", 0},
    CommandInfo{Command::SelectSimilar, "Select all like this", ICON_LC_GROUP, "menu.edit.select_similar", "", 0},
    // Ctrl+H: H, Shift+H and Alt+H hide and show, Ctrl+Shift+H shows stale lighting; a chord matches its exact modifiers.
    CommandInfo{Command::FindReplace, "Find and replace...", ICON_LC_REPLACE, "menu.edit.find_replace", "Ctrl+H", kCtrl | ImGuiKey_H},
    CommandInfo{Command::PlacementOptions, "Placement options...", ICON_LC_SHUFFLE, "menu.view.placement_options", "", 0},
    CommandInfo{Command::FaceMode, "Cut faces", ICON_LC_TRIANGLE, "menu.edit.face_mode", "", 0},
    CommandInfo{Command::PreviewBakedOnly, "Finished lights only", ICON_LC_LIGHTBULB, "menu.view.baked_only", "", 0},
    CommandInfo{Command::SaveAsTemplate, "Save as a template...", ICON_LC_LAYOUT_TEMPLATE, "menu.file.save_template", "", 0},
    CommandInfo{Command::CopyDiagnostics, "Copy diagnostics", ICON_LC_CLIPBOARD_COPY, "menu.help.copy_diagnostics", "", 0},
    CommandInfo{Command::SaveVersion, "Save version...", ICON_LC_HISTORY, "menu.file.save_version", "", 0},
    CommandInfo{Command::Versions, "Versions...", ICON_LC_HISTORY, "menu.file.versions", "", 0},
    CommandInfo{Command::SolveLighting, "Work out the game's lighting (hours)", ICON_LC_SUN, "menu.light.solve_lighting", "", 0},
    CommandInfo{Command::StopLightingSolve, "Stop solving lighting", ICON_LC_CIRCLE_X, "menu.light.stop_solving_lighting", "", 0},
    CommandInfo{Command::SelectTool, "Select", ICON_LC_MOUSE_POINTER_2, "bar.map.select", "Q", ImGuiKey_Q},
};
static_assert(kCommands.size() == static_cast<std::size_t>(Command::Count));

constexpr bool table_in_enum_order() {
    for (std::size_t i = 0; i < kCommands.size(); ++i) {
        if (kCommands[i].id != static_cast<Command>(i)) return false;
    }
    return true;
}
static_assert(table_in_enum_order(), "command_info indexes the table by the enum");

struct BoundText {
    ImGuiKeyChord chord{};
    std::string   text;
};
std::array<BoundText, kCommands.size()> g_bound_text;   // a user binding's text, kept until the binding changes

}  // namespace

std::span<const CommandInfo> command_table() { return kCommands; }

const CommandInfo& command_info(Command id) { return kCommands[static_cast<std::size_t>(id)]; }

ImGuiKeyChord command_chord(Command id) {
    ImGuiKeyChord stock = command_info(id).chord;
    if (id >= Command::ModeBuild && id <= Command::ModePublish && menus6_mutant("modes-ctrl")) stock = (stock & ~ImGuiMod_Mask_) | kCtrl;
    return effective_chord(id, stock);
}

const char* command_shortcut_text(Command id) {
    const CommandInfo&  info = command_info(id);
    const ImGuiKeyChord chord = command_chord(id);
    if (chord == info.chord) return info.shortcut;
    BoundText& bound = g_bound_text[static_cast<std::size_t>(id)];
    if (bound.chord != chord || bound.text.empty()) bound = {chord, chord_text(chord)};
    return bound.text.c_str();
}

// A hovered or dragged viewport handle reads Delete, Ctrl+D and Esc itself; the global commands must not also fire.
static bool handle_owns_key(Command id) {
    if (graph_canvas_owns_edit_keys() && (id == Command::Cut || id == Command::Copy || id == Command::Paste ||
                                          id == Command::Duplicate || id == Command::Delete || id == Command::FrameSelection)) {
        return true;
    }
    if (!ui::inspect::handles_own_edit_keys()) return false;
    return id == Command::Delete || id == Command::Duplicate || id == Command::Deselect;
}

// The keys that mean the same on every page. All others act on the map, which a page covers.
static bool works_on_a_page(Command id) {
    switch (id) {
        case Command::NewFromTemplate:
        case Command::OpenProject:
        case Command::Save:
        case Command::SaveAs:
        case Command::SaveAsTemplate:
        case Command::SaveVersion:
        case Command::Versions:
        case Command::Export:
        case Command::Play:
        case Command::Exit:
        case Command::Undo:
        case Command::Redo:
        case Command::OpenCommandSearch:
        case Command::ModeBuild:
        case Command::ModeLight:
        case Command::ModeScript:
        case Command::ModeScreens:
        case Command::ModeGamemode:
        case Command::ModePublish:
        case Command::OpenPreferences:
        case Command::Setup:
        case Command::ResetLayout:
        case Command::Shortcuts:
        case Command::UserGuide:
        case Command::About:
        case Command::CopyDiagnostics:  return true;
        default:                        return false;
    }
}

// The keys that only change what is seen of the map, never the map: they work while a tool window beside it has the focus.
static bool works_beside_a_window(Command id) {
    switch (id) {
        case Command::FrameSelection:
        case Command::HideSelection:
        case Command::IsolateSelection:
        case Command::ShowAll:
        case Command::ViewTop:
        case Command::ViewFront:
        case Command::ViewSide:
        case Command::ViewPerspective: return true;
        default:                       return false;
    }
}

UserIntent keymap_chord_pressed(Command id) {
    const CommandInfo& info = command_info(id);
    const ImGuiKeyChord chord = command_chord(id);
    const bool pressed = (chord != 0 && ImGui::IsKeyChordPressed(chord)) || (info.chord2 != 0 && ImGui::IsKeyChordPressed(info.chord2));
    if (!pressed) return UserIntent();
    return UserIntent(SolveOrigin::Shortcut, intent_frame());
}

static std::vector<Command> g_late_commands;

void run_late_commands(Shell& s) {
    for (const Command id : std::exchange(g_late_commands, {})) {
        if (!command_enabled(s, id) || (new_layout() && run_in_new_layout(s, id))) continue;
        run_command(s, id);
    }
}

void handle_shortcuts(Shell& s) {
    const ImGuiIO& io = ImGui::GetIO();
    // ImGui has closed the menu by now, so whether Esc was meant for one is known from the frame before.
    static bool menu_open = false;
    const bool  menu_was_open = std::exchange(menu_open, ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopup));
    const bool  esc_closes_menu = menu_was_open && ImGui::IsKeyPressed(ImGuiKey_Escape, false);
    // A text field owns the keyboard; RMB flight owns W A S D Q E.
    if (io.WantTextInput || s.viewport.flying) return;
    if (new_layout() && dialog_is_open()) return;
    // With a window in front its keys must not reach the map: Delete in the Log deletes no object.
    const bool page_in_front = new_layout() && !current_page().id.empty();
    const bool on_page = page_in_front || (new_layout() && !focused_tool().empty());
    const bool mouse_acts = ImGui::IsAnyMouseDown() || ImGui::IsMouseReleased(ImGuiMouseButton_Left) || ImGui::IsMouseReleased(ImGuiMouseButton_Right);
    bool       built_in_pressed = false;
    for (const CommandInfo& info : kCommands) {
        const ImGuiKeyChord chord = command_chord(info.id);
        const bool pressed = (chord != 0 && ImGui::IsKeyChordPressed(chord))
                             || (info.chord2 != 0 && ImGui::IsKeyChordPressed(info.chord2));
        built_in_pressed |= pressed;
        if (pressed && esc_closes_menu && info.id == Command::Deselect) continue;
        const bool beside_the_map = !page_in_front && s.viewport.visible;   // a page can cover the map under a floating window
        if (pressed && on_page && !works_on_a_page(info.id) && !(beside_the_map && works_beside_a_window(info.id))) {
            if (page_in_front && info.id == Command::Delete) press_page_button(s, "delete");
            if (page_in_front && info.id == Command::Duplicate) press_page_button(s, "duplicate");
            if (!page_in_front && info.id == Command::Duplicate && !handle_owns_key(info.id) && command_enabled(s, info.id)) {
                message(s, "Click the map first, then this key copies what you picked.");
            }
            continue;
        }
        if (!pressed || handle_owns_key(info.id) || !command_enabled(s, info.id)) continue;
        // These run after the windows are drawn, which then follow in the next frame: one frame for both was over 100 ms.
        // Not while the mouse acts: a click could change the pick in between. Commands after them in the table wait too, to keep the order.
        const bool edits_map = info.id == Command::Undo || info.id == Command::Redo || info.id == Command::Duplicate || info.id == Command::Delete;
        if (info.id != Command::SolveLighting && ((edits_map && !mouse_acts) || !g_late_commands.empty())) {
            g_late_commands.push_back(info.id);
            continue;
        }
        if (new_layout() && run_in_new_layout(s, info.id)) continue;
        if (info.id != Command::SolveLighting) run_command(s, info.id);
        else if (UserIntent intent = keymap_chord_pressed(info.id)) run_command(s, info.id, intent);
    }
    if (on_page) return;
    // A key the user has moved onto a built-in command stays that command's alone.
    if (!built_in_pressed) run_ext_shortcuts(s);
    handle_scene_keys(s);
}

}  // namespace echo::shell
