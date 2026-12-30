#include <imgui.h>

#include "add_catalog.hpp"
#include "add_popup.hpp"
#include "gamemode_page.hpp"
#include "scene_presets.hpp"
#include "theme.hpp"
#include "ui_frame_probe.hpp"
#include "ui_kit.hpp"
#include "kit_imgui.hpp"
#include "ui_mode.hpp"

namespace echo::shell {
namespace {

GameMutant g_mutant = GameMutant::None;

void draw_hint() {
    ImGui::Separator();
    kit::TextDisabled("Changes here are part of the level, one undo step each.");
}

void draw_gamemode_tools(Shell& s) {
    const bool  open = s.session().is_open();
    const char* no_level = open ? nullptr : ui_text("topbar.no_level");
    draw_history_tools(s, no_level);
    kit::ToolDivider();
    if (kit::BeginToolMenu("Spawn point", ICON_LC_PLUS)) {
        if (kit::MenuItem("Blue team", nullptr, false, kit::EnabledIf{open, "why.menu.no_map"})) add_from_game_toolbar(s, AddItem::SpawnBlue);
        if (kit::MenuItem("Orange team", nullptr, false, kit::EnabledIf{open, "why.menu.no_map"})) add_from_game_toolbar(s, AddItem::SpawnOrange);
        if (kit::MenuItem("Spectators", nullptr, false, kit::EnabledIf{open, "why.menu.no_map"})) add_from_game_toolbar(s, AddItem::SpawnSpectators);
        if (kit::MenuItem("Social (lobby)", nullptr, false, kit::EnabledIf{open, "why.menu.no_map"})) add_from_game_toolbar(s, AddItem::SpawnSocial);
        draw_hint();
        kit::EndToolMenu();
    }
    const char* no_goal = open ? add_disabled_reason(s, AddItem::Goal) : no_level;
    if (ModeToolButton("+ Goal", ICON_LC_GOAL, "toolbar.add_goal", kit::Tool::Plain, no_goal)) add_from_game_toolbar(s, AddItem::Goal);
    if (kit::BeginToolMenu("Combat objective", ICON_LC_PLUS)) {
        if (kit::MenuItem("Capture point", nullptr, false, kit::EnabledIf{open, "why.menu.no_map"})) add_from_game_toolbar(s, AddItem::CapturePoint);
        if (kit::MenuItem("Payload cart and track", nullptr, false, kit::EnabledIf{open, "why.menu.no_map"})) add_from_game_toolbar(s, AddItem::PayloadCart);
        if (kit::MenuItem("Track point", nullptr, false, kit::EnabledIf{open, "why.menu.no_map"})) add_from_game_toolbar(s, AddItem::TrackPoint);
        draw_hint();
        kit::EndToolMenu();
    }
    if (ModeToolButton("Trigger zone", ICON_LC_BOX, "toolbar.add_trigger", kit::Tool::Plain, no_level)) add_from_game_toolbar(s, AddItem::TriggerVolume);
    if (ModeToolButton("Teleport", ICON_LC_MAP_PIN, "toolbar.add_teleport", kit::Tool::Plain, no_level)) add_from_game_toolbar(s, AddItem::Teleport);
    if (ModeToolButton("Button", ICON_LC_MOUSE_POINTER_CLICK, "toolbar.add_button", kit::Tool::Plain, no_level)) add_from_game_toolbar(s, AddItem::Button);
    kit::ToolDivider();
    if (ModeToolButton("Save two-player test sheet", ICON_LC_TROPHY, "toolbar.two_player_sheet", kit::Tool::Plain, no_level)) save_two_player_sheet(s);
}

// Gamemode shows only the gameplay pieces in the Scene list, and leaving it puts back the filter it replaced,
// unless the user picked another one meanwhile.
struct PresetHeld {
    bool        held{};
    ScenePreset before{ScenePreset::All};
};
PresetHeld g_held;

void on_mode_change(Shell& s, UiMode from, UiMode to) {
    if (from == to) return;
    if (to == UiMode::Gamemode) {
        g_held = {true, scene_preset(s)};
        set_scene_preset(s, ScenePreset::GameplayOnly);
    } else if (from == UiMode::Gamemode && g_held.held) {
        g_held.held = false;
        if (g_mutant != GameMutant::FilterStuck && scene_preset(s) == ScenePreset::GameplayOnly) set_scene_preset(s, g_held.before);
    }
}

const ModeToolbarRegistration kGamemodeToolbar{UiMode::Gamemode, draw_gamemode_tools};
const ModeChangeRegistration  kGamemodeFilter{on_mode_change};

}  // namespace

bool add_from_game_toolbar(Shell& s, AddItem item) {
    const bool added = run_add(s, item);
    if (added && g_mutant == GameMutant::TwoSteps) run_add(s, item);
    return added;
}

}  // namespace echo::shell
