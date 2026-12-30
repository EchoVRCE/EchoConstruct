// The GUI action table: every literal Button / SmallButton / RadioButton / InvisibleButton / MenuItem / Checkbox /
// Combo / BeginCombo label in the editor's panels (src/shell-ui/app, editors/) and where the assistant reaches it.
// agent_parity_tests scans the panel sources, so a new control without a row here, or a row whose control is gone,
// fails the test. The field table after it holds the controls that scan does not read; each of its rows fails the
// test once its label leaves its file.
//
// Paths are gui_parity.hpp's (op:, read:, kind:, job:, view:, gap:). When one label means different things at several
// sites of a file, the row lists each target joined by " + ". "gap:" rows are open and listed in
// docs/creator/ai-assistant.md "What it can't do yet".
#include <algorithm>
#include <cctype>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <vector>
#include "add_catalog.hpp"
#include "gui_parity.hpp"


namespace echo::agent {

bool g_mutant_ext_parity_unchecked = false;   // w7_seam_tests --mutant ext-parity-unchecked

namespace {

struct GuiAction {
    std::string_view file;
    std::string_view label;
    std::string_view path;
};

constexpr GuiAction kGuiActions[] = {
    {"add_popup.cpp", "Add", "view:add popover"},
    {"agent_server.cpp", "Cancel", "view:agent connection dialog"},
    {"agent_server.cpp", "Copy the connection settings", "view:agent connection setup"},
    {"agent_server.cpp", "Disconnect all", "view:agent connection setup"},
    {"agent_server.cpp", "Dismiss", "view:agent connection notice"},
    {"app_main.cpp", "Try again", "job:bake_final"},
    {"issues_panel.cpp", "Try again", "job:bake_final"},
    {"play_panel.cpp", "Try again", "job:bake_final"},
    {"app_main.cpp", "Not now", "view:closes the graphics-device-reset notice"},
    {"app_main.cpp", "OK", "view:closes the graphics-device-reset notice"},
    {"arrange_menu.cpp", "Mirror...", "op:mirror"},
    {"arrange_menu.cpp", "Array...", "op:array"},
    {"arrange_menu.cpp", "Scatter...", "op:scatter"},
    {"arrange_menu.cpp", "Left edges (X)", "op:place"},
    {"arrange_menu.cpp", "Centres (X)", "op:place"},
    {"arrange_menu.cpp", "Right edges (X)", "op:place"},
    {"arrange_menu.cpp", "Bottoms (Y)", "op:place"},
    {"arrange_menu.cpp", "Middles (Y)", "op:place"},
    {"arrange_menu.cpp", "Tops (Y)", "op:place"},
    {"arrange_menu.cpp", "Back edges (Z)", "op:place"},
    {"arrange_menu.cpp", "Centres (Z)", "op:place"},
    {"arrange_menu.cpp", "Front edges (Z)", "op:place"},
    {"arrange_menu.cpp", "Along X", "op:place"},
    {"arrange_menu.cpp", "Along Y", "op:place"},
    {"arrange_menu.cpp", "Along Z", "op:place"},
    {"arrange_menu.cpp", "Snap to grid", "op:place"},
    {"arrange_menu.cpp", "Drop to floor", "op:place"},
    {"arrange_menu.cpp", "Place on top of the last selected", "op:place"},
    {"arrange_menu.cpp", "Place beside the last selected", "op:place"},
    {"arrange_menu.cpp", "Replace with the last selected's model", "op:model.swap"},
    {"arrange_menu.cpp", "Hide on Quest", "kind:actor"},
    {"arrange_menu.cpp", "Full detail on Quest", "kind:actor"},
    {"arrange_menu.cpp", "Lower detail on Quest", "kind:actor"},
    {"arrange_menu.cpp", "Lowest detail on Quest", "kind:actor"},
    {"arrange_menu.cpp", "Automatic on Quest", "kind:actor"},
    {"arrange_menu.cpp", "Rotate to the other side", "op:mirror"},
    {"arrange_menu.cpp", "Mirror image to the other side", "op:mirror"},
    {"arrange_menu.cpp", "Mirror across X", "op:mirror"},
    {"arrange_menu.cpp", "Mirror across Z", "op:mirror"},
    {"arrange_menu.cpp", "Turned copies round the centre", "op:mirror"},
    {"arrange_menu.cpp", "Level centre", "op:mirror"},
    {"arrange_menu.cpp", "Selection centre", "op:mirror"},
    {"arrange_menu.cpp", "World origin", "op:mirror"},
    {"arrange_menu.cpp", "Mirror", "op:mirror"},
    {"arrange_menu.cpp", "Make copies", "op:array"},
    {"arrange_menu.cpp", "Scatter copies", "op:scatter"},
    {"arrange_menu.cpp", "Cancel", "view:closes the Arrange popup"},
    {"assets_panel.cpp", "Reimport", "job:model_reimport"},
    {"bake_ui.cpp", "Finish lighting", "job:bake_final"},
    {"bake_ui.cpp", "Lighting options", "view:opens the bake menu, whose rows are mapped here"},
    {"bake_ui.cpp", "Cancel bake", "job:bake_final op=cancel"},
    {"bake_ui.cpp", "Stop solving lighting", "job:lighting_fit op=cancel"},
    {"bake_ui.cpp", "Keep editing", "view:the closing prompt keeps the editor open; the agent never quits the editor (Exit is view-only too)"},
    {"bake_ui.cpp", "Quit", "view:the closing prompt quits the editor, as Exit does; the agent never quits the editor"},
    {"bake_ui.cpp", "Quit now", "view:the closing prompt quits before the material store copy ends, as Exit does; the agent never quits the editor"},
    {"bake_ui.cpp", "Cancel probe check", "job:probe_check op=cancel"},
    {"bake_ui.cpp", "Cancel probe fit", "job:probe_fit op=cancel"},
    {"bake_ui.cpp", "Quick look at the lighting", "job:bake_preview"},
    {"bake_ui.cpp", "Only objects that changed", "job:bake_final only=out_of_date"},
    {"bake_ui.cpp", "Only the selected objects", "job:bake_final only=selected"},
    {"bake_ui.cpp", "Only new objects", "job:bake_final only=new"},
    {"bake_ui.cpp", "Fit reflection points to layout", "job:probe_fit"},
    {"bake_ui.cpp", "Reflections for my layout", "job:probe_fit + op:probe.reset"},
    {"bake_ui.cpp", "Show out-of-date lighting", "kind:viewport"},
    {"canvas_wiring.cpp", "Show this page", "view:shows a canvas page in the viewport"},
    {"collision_overlay_ui.cpp", "Delete", "op:smoothing.delete"},
    {"collision_overlay_ui.cpp", "Box", "op:smoothing.add"},
    {"collision_overlay_ui.cpp", "Panel", "op:smoothing.add"},
    {"collision_overlay_ui.cpp", "Collision", "view:viewport overlay"},
    {"component_suggestions.cpp", "Add", "op:add_component"},
    {"console_panel.cpp", "Copy", "view:clipboard"},
    {"console_panel.cpp", "Clear", "view:empties the Console panel's view"},
    {"content_panel.cpp", "Add directional light", "op:create"},
    {"content_panel.cpp", "Add only what is missing", "op:create"},
    {"content_panel.cpp", "Another of this screen", "op:create"},
    {"content_panel.cpp", "Cancel", "view:placement prompt"},
    {"content_panel.cpp", "Dismiss", "view:placement notice"},
    {"content_panel.cpp", "Show me", "view:frames the placed object"},
    {"content_panel.cpp", "kit", "op:create"},
    {"content_panel.cpp", "tile", "op:create"},
    {"cost_meter.cpp", "Make it fit...", "view:Preferences Play and export (the Quest texture cap)"},
    {"cost_meter.cpp", "Measure again", "read:map_cost"},
    {"cost_meter.cpp", "Set the Quest data folder", "view:Preferences Play and export"},
    {"drawer_strip.cpp", "Library", "view:drawer"},
    {"drawer_strip.cpp", "Problems", "view:drawer"},
    {"drawer_strip.cpp", "Log", "view:drawer"},
    {"drawer_strip.cpp", "Level scripts", "view:drawer"},
    {"drawer_strip.cpp", "Event links", "view:drawer"},
    {"drawer_strip.cpp", "File Editor", "view:drawer"},
    {"drawer_strip.cpp", "Open drawer", "view:drawer"},
    {"drawer_strip.cpp", "Close drawer", "view:drawer"},
    {"editors/button_editor.cpp", "Create", "op:event.mint"},
    {"editors/button_editor.cpp", "New event", "op:event.mint"},
    {"editors/canvas_editor.cpp", "Add text", "op:create"},
    {"editors/canvas_editor.cpp", "Add panel", "op:create"},
    {"editors/canvas_editor.cpp", "Add image...", "op:create"},
    {"editors/canvas_editor.cpp", "Remove element", "op:screen.reset"},
    {"editors/core_editors.cpp", "Change...", "op:model.swap"},
    {"editors/core_editors.cpp", "Edit file", "view:opens the File Editor (file.set edits it)"},
    {"editors/core_editors.cpp", "Open graph", "view:opens the graph that drives the mover (read:script reads it)"},
    {"editors/core_editors.cpp", "Add point", "op:mover.path"},
    {"editors/core_editors.cpp", "Remove point", "op:mover.path"},
    {"editors/event_xref_panel.cpp", "Go to host", "view:navigation"},
    {"editors/event_xref_panel.cpp", "Go to", "view:navigation"},
    {"editors/event_xref_panel.cpp", "Open", "view:navigation"},
    {"editors/media_editors.cpp", "Reset to effect default", "op:set_fields"},
    {"editors/media_editors.cpp", "Edit this effect's look (all its placements)", "op:effect.fork"},
    {"editors/media_editors.cpp", "Edit this effect's look (this one only)", "op:effect.fork"},
    {"editors/media_editors.cpp", "Import image...", "op:component.import_texture"},
    {"editors/objective_editors.cpp", "+", "op:set_fields"},
    {"editors/objective_editors.cpp", "x", "op:set_fields"},
    {"editors/objective_editors.cpp", "Select", "op:set_fields"},
    {"editors/script_component_editor.cpp", "+", "op:set_fields"},
    {"editors/script_component_editor.cpp", "x", "op:set_fields"},
    {"editors/script_component_editor.cpp", "Open graph", "view:opens the graph (read:script reads it)"},
    {"face_tool.cpp", "Clear", "view:clears the face selection"},
    {"face_tool.cpp", "Split off", "op:face.split"},
    {"face_tool.cpp", "Delete faces", "op:face.split"},
    {"face_tool.cpp", "Matches its visible faces", "op:face.split"},
    {"face_tool.cpp", "Stock collision, cut at the split", "op:face.split"},
    {"face_tool.cpp", "Select connected", "op:face.split"},
    {"face_tool.cpp", "Grow (30xc2xb0)", "op:face.split"},   // the scanner drops the backslash of an escape
    {"face_tool.cpp", "Select same material", "op:face.split"},
    {"face_tool.cpp", "Slice on a plane", "op:face.split"},
    {"face_tool.cpp", "Remove inside", "op:face.split"},
    {"face_tool.cpp", "Keep the arrow's side", "op:face.split"},
    {"face_tool.cpp", "Keep the other side", "op:face.split"},
    {"face_tool.cpp", "Slice - keep both halves", "op:face.split"},
    {"face_tool.cpp", "Material for these faces", "op:material.faces"},
    {"face_tool.cpp", "Add back faces", "op:material.back_faces"},
    {"file_editor_panel.cpp", "Close", "view:closes the file tab"},
    {"file_editor_panel.cpp", "Discard them and open the other file", "view:unsaved-text prompt"},
    {"file_editor_panel.cpp", "Discard", "view:unsaved-text prompt"},
    {"file_editor_panel.cpp", "Drop the edit", "op:file.set"},
    {"file_editor_panel.cpp", "Keep editing", "view:unsaved-text prompt"},
    {"file_editor_panel.cpp", "Pretty-print", "op:file.set"},
    {"file_editor_panel.cpp", "Revert to stock", "op:file.set"},
    {"file_editor_panel.cpp", "Save", "op:file.set"},
    {"file_editor_panel.cpp", "Edit file", "view:opens a file tab"},
    {"first_run.cpp", "Cancel", "view:first-run setup"},
    {"first_run.cpp", "Close", "view:first-run setup"},
    {"first_run.cpp", "Skip", "view:first-run setup"},
    {"first_run.cpp", "Stop moving", "view:first-run setup"},
    {"first_run.cpp", "Copy again from the game", "view:first-run setup"},
    {"first_run.cpp", "Choose a folder...", "view:first-run setup"},
    {"first_run.cpp", "Use the default", "view:first-run setup"},
    {"first_run.cpp", "Back", "view:first-run setup"},
    {"gamemode_page.cpp", "Keep my edits", "view:rebuild prompt"},
    {"gamemode_page.cpp", "Keep my script only", "view:rebuild prompt"},
    {"gamemode_page.cpp", "Make scoreboard on selected screen", "op:mode.scoreboard"},
    {"gamemode_page.cpp", "Make menu from selected screens", "op:mode.menu"},
    {"gamemode_page.cpp", "Remove mode logic", "op:mode.unbuild"},
    {"gamemode_page.cpp", "Reset to Stock", "op:mode.reset"},
    {"gamemode_page.cpp", "Save two-player test sheet", "view:writes a test checklist for people, not the level"},
    {"gamemode_page.cpp", "Change in Mode settings", "view:navigation"},
    {"gamemode_page.cpp", "Drop those edits and switch", "op:mode.rules_source"},
    {"gamemode_page.cpp", "Fix", "op:mode.fix"},
    {"gamemode_page.cpp", "Remove", "op:mode.part.remove"},
    {"gamemode_page.cpp", "Use selected", "op:mode.part.set"},
    {"gamemode_page.cpp", "Open the Gamemode page", "view:navigation"},
    {"getting_started_panel.cpp", "Open project...", "job:open_project"},
    {"gizmo_overlay.cpp", "Add visibility zone", "op:zone.add"},
    {"gizmo_overlay.cpp", "Defaults (all on)", "view:viewport overlay"},
    {"gizmo_overlay.cpp", "Delete selected visibility zone", "op:zone.delete"},
    {"gizmo_overlay.cpp", "Game UI screens", "view:viewport overlay"},
    {"gizmo_overlay.cpp", "Placeholder cubes", "view:viewport overlay"},
    {"gizmo_overlay.cpp", "Script points", "view:viewport overlay"},
    {"gizmo_overlay.cpp", "Show all", "view:viewport overlay"},
    {"gizmo_overlay.cpp", "Show gizmos", "view:viewport overlay"},
    {"gizmo_overlay.cpp", "Show none", "view:viewport overlay"},
    {"gizmo_overlay.cpp", "Visibility zones", "view:viewport overlay"},
    {"graph_variables_ui.cpp", "Add", "op:graph.add_variable"},
    {"graph_variables_ui.cpp", "ICON_LC_X", "op:graph.remove_variable"},
    // --- W3-PINS
    {"graph_panel.cpp", "Arrange selection", "op:graph.auto_layout"},
    {"graph_panel.cpp", "Auto-arrange", "op:graph.auto_layout"},
    {"graph_panel.cpp", "Camera position", "op:graph.set_literal"},
    {"graph_panel.cpp", "Camera direction", "op:graph.set_literal"},
    {"graph_panel.cpp", "Attach to selected", "op:graph.attach"},
    {"graph_panel.cpp", "Detach", "op:graph.detach"},
    {"graph_panel.cpp", "Attach to level", "op:graph.attach"},
    {"graph_panel.cpp", "Detach from level", "op:graph.detach"},
    {"graph_panel.cpp", "Check", "read:graph_check"},
    {"graph_panel.cpp", "Comment", "op:graph.add_comment"},
    {"graph_panel.cpp", "Make clip", "op:set_fields"},
    {"graph_panel.cpp", "Animate", "op:set_fields"},
    {"graph_panel.cpp", "Not a clip", "op:set_fields"},
    {"graph_panel.cpp", "Linear", "op:set_fields"},
    {"graph_panel.cpp", "Ease", "op:set_fields"},
    {"graph_panel.cpp", "None", "op:graph.set_literal"},
    {"graph_panel.cpp", "Pick", "op:graph.set_literal"},
    {"graph_panel.cpp", "Find usages", "read:script"},
    {"graph_panel.cpp", "New event", "op:event.mint + op:graph.set_literal"},
    {"graph_panel.cpp", "Use name", "op:graph.set_literal"},
    {"graph_panel.cpp", "By name", "op:graph.set_literal"},
    {"graph_panel.cpp", "Replace with value", "op:graph.set_literal"},
    {"graph_panel.cpp", "Set", "op:graph.add_node + op:graph.set_literal"},
    {"graph_panel.cpp", "Use selected", "op:graph.set_literal"},
    {"graph_panel.cpp", "New", "op:graph.create"},
    {"graph_panel.cpp", "From starter", "op:graph.from_starter"},
    {"graph_panel.cpp", "Attach", "op:graph.attach"},
    {"graph_panel.cpp", "key", "op:set_fields"},
    {"graph_panel.cpp", "Event", "op:graph.add_event"},
    {"graph_panel.cpp", "Case", "op:graph.add_case"},
    {"graph_panel.cpp", "Copy", "op:graph.save_pattern"},
    {"graph_panel.cpp", "Cut", "op:graph.save_pattern + op:graph.remove_nodes"},
    {"graph_panel.cpp", "Paste", "op:graph.add_pattern"},
    {"graph_panel.cpp", "Duplicate", "op:graph.save_pattern + op:graph.add_pattern"},
    {"graph_panel.cpp", "Delete", "op:graph.remove_nodes"},
    {"graph_panel.cpp", "Let scripts move it", "op:model.movable"},
    {"graph_panel.cpp", "Cancel", "view:stops the user's own script export (op:graph.export_file never waits)"},
    {"hierarchy_panel.cpp", "Show every type", "view:hierarchy filter"},
    {"hierarchy_panel.cpp", "Show none", "view:hierarchy filter"},
    {"hierarchy_panel.cpp", "Select all", "op:select"},
    {"hierarchy_panel.cpp", "Hide all", "op:view.hide"},
    {"hierarchy_panel.cpp", "Show all", "op:view.hide + op:view.show_all"},
    {"hierarchy_panel.cpp", "Lock all", "op:view.lock"},
    {"hierarchy_panel.cpp", "Unlock all", "op:view.lock"},
    {"hierarchy_panel.cpp", "Leave isolate", "op:view.isolate"},
    {"hierarchy_panel.cpp", "Isolate", "op:view.isolate"},
    {"hierarchy_panel.cpp", "Rename", "op:rename"},
    {"hierarchy_panel.cpp", "Move to top level", "op:reparent"},
    {"hierarchy_panel.cpp", "Duplicate", "op:create"},
    {"hierarchy_panel.cpp", "Delete", "op:delete"},
    {"home_page.cpp", "New map...", "job:new_project"},
    {"home_page.cpp", "Open project...", "job:open_project"},
    {"home_page.cpp", "Import a model...", "job:import_model"},
    {"home_page.cpp", "Don't import", "view:Home's import request"},
    {"home_page.cpp", "Clear recent", "view:the recent-projects list"},
    {"home_page.cpp", "Set up the game folder", "view:first-run setup"},
    {"home_page.cpp", "Getting started", "view:navigation"},
    {"home_page.cpp", "Preferences", "view:preferences"},
    {"home_page.cpp", "Continue", "view:the user opens projects"},
    {"home_page.cpp", "Blank level", "view:the new-map window"},
    {"home_page.cpp", "Copy of a game level", "view:the new-map window"},
    {"home_page.cpp", "Copy another map", "view:the new-map window"},
    {"home_page.cpp", "Fix", "view:game setup"},
    {"home_page.cpp", "Make a game mode", "view:the new-map window"},
    {"home_page.cpp", "Place kits", "view:the new-map window"},
    {"home_page.cpp", "Show me how", "view:navigation"},
    {"home_page.cpp", "Guided", "view:viewport display"},
    {"home_page.cpp", "Standard", "view:viewport display"},
    {"import_dialog.cpp", "Close", "view:import dialog"},
    {"import_dialog.cpp", "Open", "job:import_model"},
    {"import_dialog.cpp", "Browse...", "view:import dialog"},
    {"inspect_draw.cpp", "New...", "op:event.mint"},
    {"inspect_draw.cpp", "-", "op:set_fields"},
    {"inspect_draw.cpp", "Duplicate", "op:set_fields"},
    {"inspect_draw.cpp", "x", "op:set_fields"},
    {"inspect_draw.cpp", "Pick", "op:set_fields"},
    {"inspect_draw.cpp", "Picking", "op:set_fields"},
    {"inspect_draw.cpp", "Clear", "op:set_fields"},
    {"inspect_draw.cpp", "Show", "view:frames the referenced object (describe reads its label and id)"},
    {"inspector_panel.cpp", "Dismiss", "view:closes a refusal note"},
    {"inspector_panel.cpp", "Copy values", "view:clipboard"},
    {"inspector_panel.cpp", "Paste values", "op:set_fields"},
    {"inspector_panel.cpp", "Reset to defaults", "op:set_fields"},
    {"inspector_panel.cpp", "Select what uses this", "op:select"},
    {"inspector_panel.cpp", "Open in Guide", "view:opens the Guide panel at the component's section"},
    {"inspector_panel.cpp", "Edit material...", "view:opens the Material panel on the selection (material.* edits it)"},
    {"inspector_panel.cpp", "Reset to the stock value", "op:physics.set"},
    {"inspector_panel.cpp", "Frame", "view:ec_render frames its own camera"},
    {"inspector_panel.cpp", "Hide level backdrop", "view:viewport visibility of the backdrop"},
    {"inspector_panel.cpp", "Remove", "op:remove_component"},
    {"inspector_panel.cpp", "Detach", "op:light.set"},
    {"inspector_panel.cpp", "Select whole object", "op:select"},
    {"inspector_panel.cpp", "Edit light", "op:select"},
    {"quest_report_panel.cpp", "Show me", "op:select"},
    {"quest_report_panel.cpp", "Show in folder", "view:opens Explorer at the Quest pack (quest_report's folder)"},
    {"quest_report_panel.cpp", "Open the report file", "read:quest_report"},
    {"quest_report_panel.cpp", "Dismiss", "view:closes a refusal note"},
    {"quest_report_panel.cpp", "View report", "read:quest_report"},
    {"quest_report_panel.cpp", "Open the Quest report", "read:quest_report"},
    {"quest_report_panel.cpp", "Replace model on Quest...", "kind:actor"},
    {"quest_report_panel.cpp", "Use its own model", "kind:actor"},
    {"quest_report_panel.cpp", "Project world", "kind:quest"},
    {"quest_report_panel.cpp", "Lowspec world", "kind:quest"},
    {"quest_report_panel.cpp", "Everything", "view:the report's severity filter"},
    {"quest_report_panel.cpp", "Warnings only", "view:the report's severity filter"},
    {"quest_report_panel.cpp", "Shown on Quest", "kind:actor"},
    {"quest_report_panel.cpp", "Hidden on Quest", "kind:actor"},
    {"quest_report_panel.cpp", "Full detail", "kind:actor"},
    {"quest_report_panel.cpp", "Simpler", "kind:actor"},
    {"quest_report_panel.cpp", "Simplest", "kind:actor"},
    {"quest_report_panel.cpp", "PC level", "kind:quest"},
    {"quest_report_panel.cpp", "Quest level", "kind:quest"},
    {"quest_report_panel.cpp", "Keep full size textures", "kind:quest"},
    {"quest_report_panel.cpp", "Quest texture cap", "kind:quest"},
    {"checks_panel.cpp", "Fix all safe", "op:validate.fix"},
    {"checks_panel.cpp", "Check again", "read:validate"},
    {"checks_panel.cpp", "Check for Export", "read:validate"},
    {"checks_panel.cpp", "Check for Play", "read:validate"},
    {"issues_panel.cpp", "Copy details", "read:validate"},
    {"issues_panel.cpp", "Go to", "view:opens the panel the finding names"},
    {"issues_panel.cpp", "Open graph", "view:opens the script graph at the finding's node"},
    {"issues_panel.cpp", "Show me", "op:select"},
    {"issues_panel.cpp", "Check again", "read:validate"},
    {"issues_panel.cpp", "Export", "job:export"},
    {"issues_panel.cpp", "Play", "job:play"},
    {"level_sections.cpp", "Remove", "op:sound.remove_inherited + op:sound.remove_volumes"},
    {"level_sections.cpp", "Reset materials", "op:backdrop.material"},
    {"level_sections.cpp", "Show all", "view:list filter"},
    {"library_panel.cpp", "Props", "view:library tab"},
    {"library_panel.cpp", "Kits", "view:library tab"},
    {"library_panel.cpp", "Prefabs", "view:library tab"},
    {"library_panel.cpp", "Effects", "view:library tab"},
    {"library_panel.cpp", "Imported", "view:library tab"},
    {"library_panel.cpp", "Materials", "view:library tab"},
    {"library_panel.cpp", "Import model...", "job:import_model"},
    {"light_overlay.cpp", "Delete reflection point", "op:probe.delete"},
    {"light_sections.cpp", "Select", "op:select"},
    {"lighting_hooks.cpp", "Bake", "job:bake_final + job:bake_final only=out_of_date + job:bake_final only=selected + job:bake_final only=new"},
    {"lighting_hooks.cpp", "Bake this", "job:bake_final only=selected"},
    {"lighting_hooks.cpp", "New only", "job:bake_final only=new"},
    {"lighting_hooks.cpp", "Open Light & Bake", "view:switches the editor to Light mode"},
    {"lighting_hooks.cpp", "Out of date", "job:bake_final only=out_of_date"},
    {"lighting_hooks.cpp", "Selected", "job:bake_final only=selected"},
    {"lighting_hooks.cpp", "Show out-of-date lighting", "kind:viewport"},
    {"lighting_hooks.cpp", "Whole level", "job:bake_final"},
    {"lighting_panel.cpp", "Select the sun", "op:select"},
    {"material_editor_view.cpp", "Replace...", "op:texture.import + kind:material"},
    {"material_editor_view.cpp", "Use map texture...", "kind:material"},
    {"material_editor_view.cpp", "Save PNG", "op:texture.export"},
    {"material_editor_view.cpp", "Reset", "kind:material"},
    {"material_editor_view.cpp", "Reset to the look's own value", "kind:material"},
    {"material_editor_view.cpp", "Adjust...", "job:texture_recipe + op:material.texture"},
    {"material_editor_view.cpp", "Add layer...", "job:texture_recipe + op:material.texture + op:material.layers"},
    {"material_editor_view.cpp", "Add mask...", "job:texture_recipe + op:material.texture"},
    {"material_editor_view.cpp", "Remove mask", "job:texture_recipe + op:material.texture"},
    {"material_editor_view.cpp", "Up", "job:texture_recipe + op:material.texture + op:material.layers"},
    {"material_editor_view.cpp", "Down", "job:texture_recipe + op:material.texture + op:material.layers"},
    {"material_editor_view.cpp", "Image...", "job:texture_recipe + op:material.texture"},
    {"material_editor_view.cpp", "Solid colour", "job:texture_recipe + op:material.texture"},
    {"material_editor_view.cpp", "Gradient", "job:texture_recipe + op:material.texture + op:material.layers"},
    {"material_editor_view.cpp", "Radial gradient", "job:texture_recipe + op:material.texture"},
    {"material_editor_view.cpp", "Noise", "job:texture_recipe + op:material.texture + op:material.layers"},
    {"material_editor_view.cpp", "Checker", "job:texture_recipe + op:material.texture"},
    {"material_editor_view.cpp", "The current map", "job:texture_recipe + op:material.texture"},
    {"material_editor_view.cpp", "Delete", "job:texture_recipe + op:material.texture + op:material.library"},
    {"material_editor_view.cpp", "Delete it", "op:material.library"},
    {"material_editor_view.cpp", "Follow the linked tiling again", "kind:material"},
    {"material_editor_view.cpp", "Change anyway", "op:material.pass"},
    {"material_editor_view.cpp", "Keep it", "view:pass-change prompt"},
    {"material_editor_view.cpp", "Use", "kind:material + op:material.library"},
    {"material_editor_view.cpp", "Customize", "op:material.create"},
    {"material_editor_view.cpp", "This project", "view:save scope (material.library takes scope)"},
    {"material_editor_view.cpp", "My library", "view:save scope (material.library takes scope)"},
    {"material_editor_view.cpp", "Save to library", "op:material.library"},
    {"material_editor_view.cpp", "Replace it", "op:material.library"},
    {"material_editor_view.cpp", "Export file...", "op:material.file"},
    {"material_editor_view.cpp", "Import file...", "job:material_import + op:material.file"},
    {"material_editor_view.cpp", "+ New material", "op:material.create"},
    {"material_editor_view.cpp", "Tint", "job:texture_recipe + op:material.texture"},
    {"material_editor_view.cpp", "Invert", "job:texture_recipe + op:material.texture"},
    {"material_editor_view.cpp", "##visible", "job:texture_recipe + op:material.texture"},
    {"material_editor_view.cpp", "Blend", "job:texture_recipe + op:material.texture"},
    {"material_editor_view.cpp", "Size", "job:texture_recipe + op:material.texture"},
    {"material_list.cpp", "Delete", "op:material.delete"},
    {"material_list.cpp", "Edit", "view:opens the material"},
    {"material_list.cpp", "Import file...", "op:material.file"},
    {"material_list.cpp", "Pictures", "view:how the list is drawn"},
    {"material_list.cpp", "Table", "view:how the list is drawn"},
    {"material_list.cpp", "Make a copy", "op:material.create"},
    {"material_list.cpp", "New material...", "op:material.create"},
    {"material_panel.cpp", "Edit", "view:opens the Materials window (describe and set_fields on its mat: reach every control)"},
    {"material_panel.cpp", "Edit a copy", "op:material.create"},
    {"material_panel.cpp", "Paint", "view:opens the Materials window"},
    {"material_panel.cpp", "Customize", "kind:material"},
    {"material_panel.cpp", "All levels", "view:picker filter"},
    {"material_panel.cpp", "This level", "view:picker filter"},
    {"material_panel.cpp", "Every object that shares it", "op:material.set"},
    {"materials_window.cpp", "Only the selected: edit a copy", "op:material.create + op:material.assign"},
    {"materials_window.cpp", "Selected object", "view:picks a page or a list"},
    {"materials_window.cpp", "All materials", "view:picks a page or a list"},
    {"materials_window.cpp", "This map", "view:picks a page or a list"},
    {"materials_window.cpp", "Game", "view:picks a page or a list"},
    {"materials_window.cpp", "Saved", "view:picks a page or a list"},
    {"material_panel.cpp", "Cancel", "view:picker"},
    {"material_panel.cpp", "Reload", "op:texture.reload"},
    {"material_panel.cpp", "Replace...", "op:texture.import"},
    {"material_panel.cpp", "Reset material", "op:material.set"},
    {"material_panel.cpp", "Reset", "op:material.set + op:texture.reset"},
    {"material_panel.cpp", "Save as PNG...", "op:texture.export"},
    {"material_panel.cpp", "Use a texture from this map...", "op:texture.use_map"},
    {"material_panel.cpp", "Use its own material", "op:backdrop.material"},
    {"material_surface.cpp", "Change anyway...", "op:material.pass"},
    {"material_surface.cpp", "Keep the pass", "view:pass-change prompt"},
    {"material_surface.cpp", "Close", "view:picker"},
    {"material_surface.cpp", "Create", "op:material.create"},
    {"material_surface.cpp", "Make a copy", "op:material.create"},
    {"material_surface.cpp", "Use this one", "op:material.assign"},
    {"material_surface.cpp", "Reset to the game material's value", "op:material.set"},
    {"material_surface.cpp", "Replace...", "op:texture.import"},
    {"material_surface.cpp", "Reset", "op:material.set + op:texture.reset"},
    {"material_surface.cpp", "Save as PNG", "op:texture.export"},
    {"material_surface.cpp", "Use map texture...", "op:texture.use_map"},
    {"material_surface.cpp", "Reset layer", "op:material.layer_off"},
    {"material_surface.cpp", "Preset...", "op:material.preset"},
    {"material_surface.cpp", "Apply anyway", "op:material.preset"},
    {"material_surface.cpp", "Cancel", "view:preset rebase prompt"},
    {"material_surface.cpp", "Make it matte", "op:material.set"},
    {"menus.cpp", "Add Reverb Zone", "op:create"},
    {"menus.cpp", "Choose the Quest data folder...", "op:quest.source.set"},
    {"menus.cpp", "Add Sound Point (for scripts)", "op:create"},
    {"menus.cpp", "Capture point here", "op:create"},
    {"menus.cpp", "Payload cart and track here", "op:create"},
    {"menus.cpp", "Track point here", "op:track.insert"},
    {"menus.cpp", "Dim inactive layers", "view:viewport display"},
    {"menus.cpp", "Full", "view:viewport display"},
    {"menus.cpp", "Simple", "view:viewport display"},
    {"menus.cpp", "Hidden in game", "view:viewport display"},
    {"menus.cpp", "Level backdrop", "view:viewport display"},
    {"menus.cpp", "Volumetric lights", "view:viewport display"},
    {"menus.cpp", "Cancel", "op:quest.level.cancel"},
    {"menus.cpp", "Clear Recent", "view:the recent-projects list"},
    {"menus.cpp", "Classic", "kind:preferences"},
    {"menus.cpp", "New (preview)", "kind:preferences"},
    {"menus.cpp", "Import Model...", "job:import_model"},
    {"menus.cpp", "Map cost", "kind:viewport"},
    {"menus.cpp", "Add reflection probe here", "op:probe.add"},
    {"mesh_export_ui.cpp", "At the origin...", "op:mesh.export"},
    {"mesh_export_ui.cpp", "Whole object as one model...", "op:mesh.export"},
    {"mesh_export_ui.cpp", "With world position...", "op:mesh.export"},
    {"mesh_export_ui.cpp", "Extract...", "op:mesh.export"},
    {"mode_toolbars.cpp", "Undo", "op:undo"},
    {"mode_toolbars.cpp", "Redo", "op:redo"},
    {"mode_toolbars.cpp", "Move", "view:transform tool"},
    {"mode_toolbars.cpp", "Rotate", "view:transform tool"},
    {"mode_toolbars.cpp", "Scale", "view:transform tool"},
    {"mode_toolbars.cpp", "Local", "view:gizmo space"},
    {"mode_toolbars.cpp", "World", "view:gizmo space"},
    {"mode_toolbars.cpp", "Faces", "view:face mode"},
    {"mode_toolbars.cpp", "Measure", "view:measure tool"},
    {"mode_toolbars.cpp", "Frame", "view:frame the selection"},
    {"new_project_wizard.cpp", "Cancel", "view:the user creates projects"},
    {"new_project_wizard.cpp", "Create map", "job:new_project"},
    {"new_project_wizard.cpp", "A map file...", "view:the user creates projects"},
    {"new_project_wizard.cpp", "Load it inside a custom copy of the host", "view:the user creates projects"},
    {"node_library_panel.cpp", "Cancel", "view:node picker"},
    {"node_library_panel.cpp", "Add to graph", "op:graph.add_node"},
    {"node_library_panel.cpp", "Insert", "op:graph.add_pattern"},
    {"object_templates.cpp", "New object from template...", "op:create"},
    {"prefab_ui.cpp", "Apply to selection", "op:prefab.apply"},
    {"prefab_ui.cpp", "Path...", "op:mover.path"},
    {"prefab_ui.cpp", "All my projects", "op:prefab.save"},
    {"prefab_ui.cpp", "Save the selected object", "op:prefab.save"},
    {"prefab_ui.cpp", "This project", "op:prefab.save"},
    {"prefab_ui.cpp", "Replace the saved object of that name", "op:prefab.save"},
    {"play_panel.cpp", "Show Game setup", "view:scrolls the Play panel to Game setup, which says what Play still needs"},
    {"play_panel.cpp", "Cancel", "view:play prompt"},
    {"play_panel.cpp", "Check the maps folder again", "view:play prompt"},
    {"play_panel.cpp", "Launch anyway", "job:play"},
    {"play_panel.cpp", "Move to maps\\old", "view:play setup moves the user's old maps aside in the install"},
    {"play_panel.cpp", "Save as a copy", "job:export"},
    // --- W2-PUBLISH
    {"play_panel.cpp", "Use this view", "op:publish.thumbnail"},
    {"play_panel.cpp", "Choose a picture", "op:publish.thumbnail"},
    {"rules_sections.cpp", "Add setting", "op:mode.setting"},
    {"rules_sections.cpp", "Remove", "op:mode.setting"},
    {"rules_sections.cpp", "Add", "op:create"},
    {"rules_sections.cpp", "Add combat body zones", "op:create"},
    {"screens_page.cpp", "100%", "view:page zoom"},
    {"screens_page.cpp", "Fit", "view:page zoom"},
    {"screens_page.cpp", "Edit", "view:shows the page"},
    {"screens_page.cpp", "Game default", "view:shows the page"},
    {"screens_page.cpp", "Open graph", "view:opens the graph (read:script reads it)"},
    {"screens_page.cpp", "Remove element", "op:screen.reset"},
    {"screens_page.cpp", "Default", "op:set_fields"},
    {"screens_page.cpp", "Disable (no hover, no press)", "op:set_fields"},
    {"screens_page.cpp", "Redirect: send another event", "op:set_fields"},
    {"screens_page.cpp", "Replace: do what another button does", "op:set_fields"},
    {"screens_page.cpp", "Copy this button", "op:screen.button"},
    {"screens_page.cpp", "Show live value...", "op:mode.part.add"},
    {"screens_page.cpp", "Make unique for this screen", "op:screen.button"},
    {"screens_page.cpp", "Share with every screen again", "op:screen.button"},
    {"settings_panel.cpp", "Browse", "view:preferences + op:quest.source.set"},
    {"settings_panel.cpp", "Classic", "kind:preferences"},
    {"settings_panel.cpp", "New", "kind:preferences"},
    {"settings_panel.cpp", "Automatic", "view:preferences"},
    {"settings_panel.cpp", "Open the setup page", "view:first-run setup"},
    {"settings_panel.cpp", "Export skill...", "view:writes the assistant's skill files for the user's AI client (read:docs serves the same text)"},
    {"settings_panel.cpp", "Autosave unsaved changes", "view:preferences"},
    {"spawn_chip.cpp", "Select team spawns", "op:select"},
    {"stock_graph_view.cpp", "Back to graphs", "view:navigation"},
    {"stock_scripts_panel.cpp", "Open as graph", "op:graph.open_stock"},
    {"stock_scripts_panel.cpp", "Open graph", "view:opens the graph"},
    {"stock_scripts_panel.cpp", "Replace with graph", "op:stock_script.replace"},
    {"stock_scripts_panel.cpp", "Set up the script compiler", "view:toolchain setup"},
    {"stock_scripts_panel.cpp", "Select hosts", "op:select"},
    {"stock_scripts_panel.cpp", "Switch off for this map", "op:stock_script.set"},
    {"stock_scripts_panel.cpp", "Switch back on", "op:stock_script.set"},
    {"toasts.cpp", "Dismiss", "view:closes a notification; the log keeps the line (read:log)"},
    {"toasts.cpp", "Show in Log", "view:opens the Console panel (read:log)"},
    {"toolchain_ui.cpp", "Cancel", "view:toolchain setup"},
    {"toolchain_ui.cpp", "Read Microsoft's licence terms", "view:opens the licence page"},
    {"toolchain_ui.cpp", "Download and install", "view:toolchain setup; installing accepts Microsoft's licence, which only the user can do"},
    {"toolchain_ui.cpp", "Install for me...", "view:toolchain setup; installing accepts Microsoft's licence, which only the user can do"},
    {"toolchain_ui.cpp", "Copy steps", "view:clipboard"},
    {"top_bar.cpp", "Menu", "view:app menu"},
    {"top_bar.cpp", "Build", "view:workspace mode"},
    {"top_bar.cpp", "Light & Bake", "view:workspace mode"},
    {"top_bar.cpp", "Script", "view:workspace mode"},
    {"top_bar.cpp", "Screens", "view:workspace mode"},
    {"top_bar.cpp", "Gamemode", "view:workspace mode"},
    {"top_bar.cpp", "Publish", "view:workspace mode"},
    {"top_bar.cpp", "User Guide", "view:guide"},
    {"top_bar.cpp", "Preferences", "view:preferences"},
    {"validation_panel.cpp", "Open Problems", "view:opens the Problems list (read:problems)"},
    {"validation_panel.cpp", "Open graph", "view:opens the script graph at the finding's node"},
    {"validation_panel.cpp", "Show me", "op:select"},
    {"validation_panel.cpp", "Cancel", "view:fix prompt"},
    {"validation_panel.cpp", "Fix all safe", "op:validate.fix"},
    {"viewport_panel.cpp", "Show all", "op:view.show_all"},
    {"vis_zones_panel.cpp", "Auto", "kind:actor"},
    {"vis_zones_panel.cpp", "Always visible", "kind:actor"},
    {"vis_zones_panel.cpp", "Tied to zones", "kind:actor"},
    {"vis_zones_panel.cpp", "Delete zone", "op:zone.delete"},
    {"vis_zones_panel.cpp", "Off", "op:zone.preview"},
    {"vis_zones_panel.cpp", "Ghost", "op:zone.preview"},
    {"vis_zones_panel.cpp", "Hide", "op:zone.preview"},
    {"vis_zones_panel.cpp", "Reset", "kind:vis_zone"},
    {"vis_zones_panel.cpp", "Select them", "op:select"},
    {"vis_zones_panel.cpp", "Add zone", "op:zone.add"},
    {"volumetric_light_ui.cpp", "Delete", "op:volumetric.delete"},
    {"volumetric_light_ui.cpp", "Duplicate", "op:volumetric.duplicate"},
    {"volumetric_light_ui.cpp", "Add soft light block", "op:volumetric.add"},
    // Checkboxes, combos and widgets without visible text (scanned by their ID).
    {"agent_server.cpp", "Let an AI assistant work in the editor", "view:the user's consent: an agent never grants itself access"},
    {"agent_server.cpp", "It may ask to Play or Export", "view:the user's consent to agent scopes"},
    {"agent_server.cpp", "It may replace files without asking", "view:the user's consent: an agent never grants itself access"},
    {"agent_server.cpp", "##assistant_may", "view:the user's consent to agent scopes"},
    {"agent_server.cpp", "Show what it does", "view:opens the Assistant window"},
    {"agent_server.cpp", "Undo the assistant's last change", "op:undo"},
    {"assets_panel.cpp", "Reimport when the file changes", "kind:import_source"},
    {"assets_panel.cpp", "Include the file's lights", "op:create"},
    {"bake_ui.cpp", "##bake_row", "job:bake_final"},
    {"bake_ui.cpp", "Soft light blocks light surfaces too", "job:bake_final volume_lights"},
    {"canvas_wiring.cpp", "Show page", "view:shows a canvas page in the viewport"},
    {"canvas_wiring.cpp", "Open page", "op:select"},
    {"collision_overlay_ui.cpp", "##stops", "op:smoothing.filter"},
    {"content_panel.cpp", "Visible at level start", "op:create"},
    {"content_panel.cpp", "##category", "view:Content palette filter"},
    {"content_panel.cpp", "##scope", "view:Content palette filter"},
    {"editors/canvas_editor.cpp", "##canvas_preview", "view:the canvas preview the pointer hovers"},
    {"editors/core_editors.cpp", "Collision off while open", "op:mover.make"},
    {"editors/core_editors.cpp", "Open on", "op:mover.make"},
    {"editors/core_editors.cpp", "Close on", "op:mover.make"},
    {"editors/objective_editors.cpp", "##up", "op:set_fields"},
    {"editors/objective_editors.cpp", "##down", "op:set_fields"},
    {"editors/script_component_editor.cpp", "##v", "kind:component"},
    {"effect_editor.cpp", "Effect", "view:picks which copy of the effect the editor shows (kind:effect_recipe lists each)"},
    {"face_tool.cpp", "##face_material", "op:material.faces"},
    {"face_tool.cpp", "Also cut collision in front/behind", "op:face.split"},
    {"face_tool.cpp", "Cut box", "op:face.split"},
    {"face_tool.cpp", "Close cut ends", "op:face.split"},
    {"gamemode_page.cpp", "##gamemode_gametype_pick", "op:mode.basics"},
    {"gamemode_page.cpp", "##gamemode_offer", "op:mode.create"},
    {"gamemode_page.cpp", "##event", "op:mode.part.set"},
    {"gamemode_page.cpp", "##element", "op:mode.part.set"},
    {"gamemode_page.cpp", "##choice", "op:mode.part.set"},
    {"gamemode_page.cpp", "##rules_from", "op:mode.rules_source"},
    {"getting_started_panel.cpp", "ICON_LC_BOOK_OPEN", "view:opens the Guide at the step's section (read:docs reads it)"},
    {"graph_panel.cpp", "##graph", "view:picks the graph the panel shows (read:script reads any)"},
    {"graph_panel.cpp", "##v", "op:graph.set_literal"},
    {"graph_variables_ui.cpp", "##kind", "op:graph.add_variable"},
    {"graph_panel.cpp", "skip on fast-forward", "op:graph.connect_play"},
    {"graph_panel.cpp", "Wait for delayed init", "op:graph.set_delayinit"},
    {"graph_panel.cpp", "ICON_LC_X", "op:graph.set_clip + op:graph.remove_event + op:graph.disconnect_port + op:graph.remove_case"},
    {"guide_panel.cpp", "##guide_jump", "view:Guide navigation (read:docs reads the sections)"},
    {"hierarchy_panel.cpp", "Group by type", "view:hierarchy grouping"},
    {"hierarchy_panel.cpp", "##filter", "view:opens the hierarchy filter, whose rows are mapped here"},
    {"hierarchy_panel.cpp", "##top_level", "op:reparent + op:select"},
    {"import_dialog.cpp", "Keep file positions", "job:import_model"},
    {"import_dialog.cpp", "Up axis", "job:import_model up"},
    {"import_dialog.cpp", "##discard_import", "view:discards a pending import before anything reaches the level"},
    {"inspector_panel.cpp", "##on", "op:physics.set"},
    {"inspector_panel.cpp", "##grabbable", "op:physics.set"},
    {"inspector_panel.cpp", "##collision_preset", "op:collision.set"},
    {"inspector_panel.cpp", "##collision_shape", "op:collision.set"},
    {"inspector_panel.cpp", "##collision_surface", "op:collision.set"},
    {"inspector_panel.cpp", "All", "op:light.set"},
    {"inspector_panel.cpp", "Finished shadow", "op:light.set"},
    {"inspector_panel.cpp", "Live shadow", "op:light.set"},
    {"inspector_panel.cpp", "Light in the air", "op:light.set"},
    {"inspector_panel.cpp", "Light shaft", "op:light.set"},
    {"inspector_panel.cpp", "This is the level's sun", "op:light.set"},
    {"inspector_panel.cpp", "Keep original lighting", "op:bake.keep"},
    {"inspector_panel.cpp", "##swatch", "view:shows the light's colour (no picker)"},
    {"inspect_draw.cpp", "##picker", "op:set_fields"},
    {"inspect_draw.cpp", "##v", "op:set_fields"},
    {"level_sections.cpp", "##rules_parent", "op:level.set"},
    {"level_sections.cpp", "##rules_host", "op:level.host"},
    {"level_sections.cpp", "##rules_replaces", "op:level.host"},
    {"new_project_wizard.cpp", "Remove the backdrop", "op:level.set"},
    {"light_sections.cpp", "##env_on", "op:level.set"},
    {"material_panel.cpp", "How", "op:material.set"},
    {"material_surface.cpp", "Pass", "op:material.pass"},
    {"material_surface.cpp", "This level only", "view:material list filter"},
    {"material_surface.cpp", "##pass", "view:material list filter"},
    {"mesh_export_ui.cpp", "Keep world position", "op:mesh.export"},
    {"mesh_export_ui.cpp", "Every LOD", "op:mesh.export"},
    {"node_library_panel.cpp", "Proven forms only", "view:palette filter (read:script's catalog lists every type)"},
    {"node_library_panel.cpp", "Show unavailable", "view:palette filter (read:script's catalog lists every type)"},
    {"node_library_panel.cpp", "##kind", "view:palette filter (read:script's catalog lists every type)"},
    {"object_templates.cpp", "Collision", "op:create"},
    {"play_panel.cpp", "##game_mode", "op:level.set"},
    {"play_panel.cpp", "Bake before Play", "view:the user's own Play button preference (job:play runs what the agent asks)"},
    {"play_panel.cpp", "Full re-bake on export", "view:the user's own Export preference (job:bake_final then job:export do it)"},
    {"play_panel.cpp", "Don't check the game version", "view:a safety check only the user may turn off"},
    {"play_panel.cpp", "Allow unbaked imports as movables (experimental)", "kind:play_preferences"},
    {"rules_sections.cpp", "##value", "op:rules.set"},
    {"rules_sections.cpp", "Off", "op:rules.set"},
    {"rules_sections.cpp", "ICON_LC_ROTATE_CCW", "op:rules.set"},
    {"rules_sections.cpp", "##rules_variant", "op:mode.basics"},
    {"rules_sections.cpp", "##rules_mode", "op:level.set"},
    {"rules_sections.cpp", "##rules_graph", "op:graph.set_mode_rules"},
    {"rules_sections.cpp", "##combat_mode", "op:create"},
    {"rules_sections.cpp", "##kind", "op:mode.setting"},
    {"screens_page.cpp", "##screen", "view:picks the screen the page shows"},
    {"screens_page.cpp", "##page", "view:page"},
    {"screens_page.cpp", "##prev", "view:page"},
    {"screens_page.cpp", "##next", "view:page"},
    {"screens_page.cpp", "##screen_canvas", "op:screen.layout + view:pans and zooms the page"},
    {"screens_page.cpp", "##redirect_from", "op:screen.button"},
    {"screens_page.cpp", "##redirect_to", "op:screen.button"},
    {"screens_page.cpp", "##replace_from", "op:screen.button"},
    {"sound_zones_card.cpp", "Reverb", "kind:sound_zone"},
    {"stock_scripts_panel.cpp", "##graph", "op:stock_script.replace"},
    {"vis_zones_panel.cpp", "Mode", "kind:vis_zone"},
    {"vis_zones_panel.cpp", "As the game sees it from the selected zone", "read:visibility_from"},
    {"vis_zones_panel.cpp", "Show zones in the viewport", "view:viewport overlay"},
    {"vis_zones_panel.cpp", "##vis_tie", "kind:actor"},
    {"viewport_panel.cpp", "##viewport_input", "view:viewport camera and picking (op:select and op:transform reach what it edits)"},
    {"volumetric_light_ui.cpp", "##fade_type", "kind:volumetric"},
    // --- W3-LIBRARY
    {"assets_panel.cpp", "Import...", "job:import_model"},
    {"assets_panel.cpp", "Import a model...", "job:import_model"},
    {"assets_panel.cpp", "Learn how", "view:user guide section"},
    {"content_panel.cpp", "All", "view:library shelf"},
    {"content_panel.cpp", "Favourites", "op:library.lists"},
    {"content_panel.cpp", "Recent", "op:library.lists"},
    // --- W3-POST
    {"light_sections.cpp", "Customize", "op:post.customize"},
    // --- W3-POLISH
    {"mode_toolbars.cpp", "Duplicate", "op:create"},
    {"mode_toolbars.cpp", "Delete", "op:delete"},
    {"mode_toolbars.cpp", "Fewer panels", "view:panel layout"},
    {"mode_toolbars.cpp", "All panels", "view:panel layout"},
    // --- W3-FLIP
    {"app_main.cpp", "Switch to Classic", "kind:preferences"},
    {"app_main.cpp", "Keep the new layout", "view:the one-time new layout notice"},
    // --- W4-ROUTE
    {"graph_panel.cpp", "Find references", "op:script.refs"},
    {"graph_panel.cpp", "Use selected's position", "op:graph.set_literal"},
    // --- W4-MATLAYERS
    {"material_editor_view.cpp", "Colour", "op:material.layers"},
    {"material_editor_view.cpp", "Edge wear", "op:material.layers"},
    {"material_editor_view.cpp", "A map", "op:material.layers"},
    {"material_editor_view.cpp", "One channel of a map", "op:material.layers"},
    {"material_editor_view.cpp", "Remove", "op:material.layers"},
    // --- W4-SNAP
    {"placement_vary.cpp", "Reset", "op:snap.options"},
    // --- W4-PLAY
    {"play_panel.cpp", "Go to", "view:opens the Problems list; read:problems lists the same rows"},
    // --- W4-FIND
    {"find_replace.cpp", "Replace all", "op:find.replace"},
    {"find_replace.cpp", "Go to", "op:select"},
    {"find_replace.cpp", "Rename selected", "op:find.rename"},
    {"find_replace.cpp", "Rename found", "read:find.query + op:find.rename"},
    // --- W4-SHARE
    {"versions_panel.cpp", "Save version", "op:version.save"},
    {"versions_panel.cpp", "Restore", "op:version.restore"},
    {"library_panel.cpp", "Export file...", "op:share.export"},
    {"library_panel.cpp", "Open a kit or prefab file...", "op:share.import"},
    {"library_panel.cpp", "Save selection as kit...", "op:kit.save_selection"},
    {"library_panel.cpp", "Save kit", "op:kit.save_selection"},
    {"library_panel.cpp", "Cancel", "view:closes the Save selection as kit dialog"},
    {"versions_panel.cpp", "Cancel", "view:closes the Restore version dialog"},
    {"assets_panel.cpp", "Remove", "op:model.remove"},
    // --- W2-SCENE
    {"hierarchy_panel.cpp", "All", "op:scene.find"},
    {"hierarchy_panel.cpp", "Gameplay", "op:scene.find"},
    {"hierarchy_panel.cpp", "Lights", "op:scene.find"},
    {"hierarchy_panel.cpp", "Sounds", "op:scene.find"},
    {"hierarchy_panel.cpp", "Group selection", "op:scene.group"},
    {"hierarchy_panel.cpp", "Ungroup", "op:scene.ungroup"},
    {"hierarchy_panel.cpp", "Select similar", "op:scene.similar"},
    {"hierarchy_panel.cpp", "Select same material", "op:scene.similar"},
    {"viewport_bookmarks.cpp", "Go here", "op:scene.go"},
    {"viewport_bookmarks.cpp", "Save the current view here", "op:scene.bookmark"},
    // --- W2-LEVEL
    {"level_rules_panel.cpp", "Open the Gamemode page", "view:the Gamemode page"},
    {"level_rules_panel.cpp", "Open Light & Bake", "view:workspace mode"},
    {"settings_panel.cpp", "Simple", "view:panel set"},
    {"settings_panel.cpp", "Full", "view:panel set"},
    // --- W5-TEMPLATES
    {"home_page.cpp", "Save this map as a template", "view:the user creates projects"},
    {"home_page.cpp", "Create map", "view:the user creates projects"},
    {"home_page.cpp", "Save template", "job:save_template"},
    // --- W2-GAME
    {"gamemode_page.cpp", "Next to fix", "view:navigation"},
    {"gamemode_toolbar.cpp", "Trigger zone", "op:create"},
    {"gamemode_toolbar.cpp", "Teleport", "op:create"},
    {"gamemode_toolbar.cpp", "Button", "op:create"},
    {"gamemode_toolbar.cpp", "Save two-player test sheet", "view:writes a test checklist for people, not the level"},
    {"gamemode_toolbar.cpp", "Blue team", "op:create"},
    {"gamemode_toolbar.cpp", "Orange team", "op:create"},
    {"gamemode_toolbar.cpp", "Spectators", "op:create"},
    {"gamemode_toolbar.cpp", "Social (lobby)", "op:create"},
    {"gamemode_toolbar.cpp", "Capture point", "op:create"},
    {"gamemode_toolbar.cpp", "Payload cart and track", "op:create"},
    // --- W4-ADD2
    {"gamemode_toolbar.cpp", "+ Goal", "op:create"},
    {"gamemode_toolbar.cpp", "Track point", "op:track.insert"},
    // --- W5-CARDS
    {"editors/core_editors.cpp", "Add entry", "op:set_fields"},
    {"editors/core_editors.cpp", "Remove", "op:set_fields"},
    // --- W5-COMPONENTS
    // --- W5-IMPORTMAT
    {"import_dialog.cpp", "Pick materials...", "op:select"},
    // --- W5-LIGHT
    // --- W6-IMPORT
    {"source_watch_ui.cpp", "Always for this model", "kind:import_source + job:model_reimport"},
    {"source_watch_ui.cpp", "Edit in Blender", "view:opens the source file in Blender (an app outside the editor)"},
    {"source_watch_ui.cpp", "Ignore", "view:source file change chip"},
    {"source_watch_ui.cpp", "OK", "view:source file change chip"},
    {"source_watch_ui.cpp", "Open source file", "view:opens the source file in the system's app for its type"},
    {"source_watch_ui.cpp", "Reimport", "job:model_reimport"},
    {"source_watch_ui.cpp", "Locate the file...", "job:model_reimport"},
    // --- W6-AGENT
    {"assets_panel.cpp", "Locate the file...", "job:model_reimport"},
    {"edit_gate.cpp", "Open map...", "view:the user opens projects"},
    {"edit_gate.cpp", "New map...", "view:the new-map window"},
    // --- W6-PATTERNS (W6b): the Graph file menu
    {"graph_panel.cpp", "Save as my pattern...", "op:graph.save_pattern"},
    {"graph_panel.cpp", "Export graph...", "op:graph.export_file"},
    {"graph_panel.cpp", "Import graph...", "op:graph.import_file"},
    // --- W6-MENUS
    {"menus.cpp", "Save template", "job:save_template"},
    {"guide_panel.cpp", "Back to the user guide", "read:docs"},
    // --- W6b-MENUS
    {"menus.cpp", "Save version", "op:version.save"},
    // --- W4-PREFS
    {"settings_panel.cpp", "Rebind", "kind:preferences"},
    {"settings_panel.cpp", "Reset", "kind:preferences"},
    {"settings_panel.cpp", "Clear", "kind:preferences"},
    {"settings_panel.cpp", "Reset all", "kind:preferences"},
    // --- TRAIN-S: checkboxes, combos and ID-only widgets the scan reads since 4E
    {"editors/core_editors.cpp", "Repeat", "op:mover.path"},
    {"editors/core_editors.cpp", "Start on", "op:mover.path"},
    {"find_replace.cpp", "##find_scope", "read:find.query + op:find.replace"},
    {"hierarchy_panel.cpp", "Material", "op:scene.find"},
    {"import_dialog.cpp", "##dismiss_import_result", "view:dismisses the import summary; job:import_model's result holds the same lines"},
    {"library_panel.cpp", "##share_pick", "op:share.export"},
    {"light_sections.cpp", "##post_tone_type", "op:post.set"},
    {"material_editor_view.cpp", "Paints", "op:material.layers"},
    {"material_editor_view.cpp", "Map", "op:material.layers"},
    {"material_editor_view.cpp", "Channel", "op:material.layers"},
    {"material_editor_view.cpp", "Round", "op:material.layers"},
    {"material_editor_view.cpp", "Mask", "op:material.layers"},
    {"placement_vary.cpp", "Random turn", "op:snap.options"},
    {"placement_vary.cpp", "Random size", "op:snap.options"},
    {"placement_vary.cpp", "Align to surface", "op:snap.options"},
    {"play_panel.cpp", "Next version on each Export", "kind:publish"},
    {"play_panel.cpp", "Start from", "op:play.start"},
    {"play_panel.cpp", "Spawn point", "op:play.start"},
    {"json_config_card.cpp", "##json_settings_file", "op:set_fields"},
    {"arrange_menu.cpp", "Drop each copy onto the floor", "op:array"},
    {"arrange_menu.cpp", "Random turn", "op:scatter"},
    {"arrange_menu.cpp", "Random size", "op:scatter"},
    {"arrange_menu.cpp", "Swap teams on spawns and goals", "op:mirror"},
    {"graph_panel.cpp", "Next match", "view:steps to the next match in the open graph"},
    {"graph_panel.cpp", "Previous match", "view:steps to the previous match in the open graph"},
    {"graph_panel.cpp", "Close the find bar", "view:closes the graph's find bar"},
    {"inspect_draw.cpp", "##object", "op:set_fields"},
    {"settings_panel.cpp", "Colour-blind safe colours", "kind:preferences"},
    {"settings_panel.cpp", "High contrast", "kind:preferences"},
    {"settings_panel.cpp", "Invert Y", "kind:preferences"},
    {"tool_windows.cpp", "Open in its own window", "view:opens a window"},
    {"tool_windows.cpp", "ICON_LC_PICTURE_IN_PICTURE_2", "view:moves a tool window"},
    {"tool_windows.cpp", "ICON_LC_PANEL_RIGHT", "view:moves a tool window"},
    {"workspace_host.cpp", "##fold", "view:folds a side column"},
    {"workspace_host.cpp", "Show the window", "view:opens a window"},
    {"workspace_host.cpp", "Back to the main screen", "view:moves a tool window"},
    {"title_row.cpp", "title.window", "view:opens the Window menu"},
    {"bar_script.cpp", "Run on the selected object too", "op:graph.attach"},
    {"bar_script.cpp", "Show what runs it", "op:select"},
    {"bar_script.cpp", "Only proven nodes", "view:filters a list"},
    {"bar_script.cpp", "Also the ones that can't be used yet", "view:filters a list"},
    {"bar_script.cpp", "##node_kind", "view:filters a list"},
    {"screens_page.cpp", "This screen", "view:picks a page or a list"},
    {"screens_page.cpp", "All screens", "view:picks a page or a list"},
    {"library_panel.cpp", "Sets and moving objects...", "view:filters a list"},
    {"library_part.cpp", "##prop_filter", "view:filters a list"},
    {"library_part.cpp", "##from_level", "view:filters a list"},
    {"lighting_panel.cpp", "Select the first", "op:select"},
    {"finish_lighting.cpp", "Finish lighting", "job:bake_final"},
    {"finish_lighting.cpp", "Cancel", "job:bake_final op=cancel"},
    {"map_settings.cpp", "##section", "view:picks a page or a list"},
    {"map_settings.cpp", "Copy start command", "view:clipboard"},
    {"inspector_panel.cpp", "Set it bit by bit...", "kind:actor"},
    {"export_window.cpp", "Save it somewhere else...", "view:the user picks the folder; job:export writes to the project's own"},
    {"export_window.cpp", "Save it next to my map", "view:the user picks the folder; job:export writes to the project's own"},
    {"export_window.cpp", "Copy path", "view:clipboard; job:export's result names the file"},
    {"export_window.cpp", "Show them in Check map", "read:validate"},
    {"export_window.cpp", "Change its name or info", "op:level.set"},
    {"export_window.cpp", "Change it in Details", "op:select"},
    {"export_window.cpp", "Put the old map back", "view:the user's own click puts back the file his export replaced"},
    {"export_window.cpp", "Skip it", "view:the user's own click leaves out the file for game servers"},
    {"export_window.cpp", "Let scripts move it", "op:model.movable"},
    {"export_window.cpp", "Make the small file", "view:the user makes files to share"},
    {"changes_map.cpp", "Show in folder", "view:opens Explorer"},
    {"first_run.cpp", "Copy the game's files", "view:first-run setup"},
    {"gamemode_page.cpp", "Use the mode beside my script", "op:mode.create"},
    {"gamemode_page.cpp", "Replace my edits", "op:mode.build"},
    {"gamemode_page.cpp", "Replace my changes", "op:mode.build"},
    {"gamemode_page.cpp", "Choose the mode and replace my edits", "op:mode.create"},
    {"gamemode_page.cpp", "Open the script", "view:opens a page"},
    {"maps_window.cpp", "##corner", "view:the user creates projects"},
    {"maps_window.cpp", "newmap.copy_map", "view:the user creates projects"},
    {"maps_window.cpp", "maps_window.copy_level", "view:the user creates projects"},
    {"maps_window.cpp", "Don't wait", "view:the user creates projects"},
    {"new_project_wizard.cpp", "##picture", "view:the user creates projects"},
    {"new_project_wizard.cpp", "Replace", "view:the user creates projects"},
    {"material_panel.cpp", "Change them", "op:material.convert"},
    {"material_panel.cpp", "Use custom material...", "op:material.create"},
    {"play_panel.cpp", "This project adds its own launch arguments", "op:level.set"},
    {"zone_actions_card.cpp", "Open", "view:opens a page"},
    {"zone_actions_card.cpp", "Change", "op:trigger.action"},
    {"zone_actions_card.cpp", "Remove", "op:trigger.action"},
    {"zone_actions_card.cpp", "Pick what happens", "op:trigger.action"},
    {"zone_actions_card.cpp", "Add another", "op:trigger.action"},
    // Wave 7: each UI packet's rows, in its own file (WAVE7 5.3 item 5).
#define W7_GUI_ACTIONS
#include "gui_actions_w7_screens.inc"
#include "gui_actions_w7_why.inc"
#include "gui_actions_w7_models.inc"
#include "gui_actions_w7_ndk.inc"
#include "gui_actions_w7_share.inc"
#include "gui_actions_w7_view_tools.inc"
#include "gui_actions_w7_view_debug.inc"
#include "gui_actions_w7_gameplay.inc"
#include "gui_actions_w7_heal.inc"
#include "gui_actions_w7_select.inc"
#include "gui_actions_w7_vars.inc"
#include "gui_actions_w7_nav.inc"
#include "gui_actions_w7_buttons.inc"
#include "gui_actions_w7_kit.inc"
#include "gui_actions_w7_func.inc"
#undef W7_GUI_ACTIONS
    // The FW wave: each packet's rows, in its own file (FEATURES_MASTER_DESIGN 2.0 item 5).
#define FW_GUI_ACTIONS
#include "gui_actions_fw_origin.inc"
#include "gui_actions_fw_r_probe.inc"
#include "gui_actions_fw_r_audio.inc"
#include "gui_actions_fw_r_surf.inc"
#include "gui_actions_fw_r_nav.inc"
#include "gui_actions_fw_kiosk.inc"
#include "gui_actions_fw_needs.inc"
#include "gui_actions_fw_volumes.inc"
#include "gui_actions_fw_files.inc"
#include "gui_actions_fw_values.inc"
#include "gui_actions_fw_nogame.inc"
#include "gui_actions_fw_port_a.inc"
#include "gui_actions_fw_port_b.inc"
#include "gui_actions_fw_ux_1.inc"
#include "gui_actions_fw_docs_1.inc"
#include "gui_actions_fw_materials.inc"
#include "gui_actions_fw_models.inc"
#include "gui_actions_fw_guide.inc"
#include "gui_actions_fw_tubes.inc"
#include "gui_actions_fw_screens3.inc"
#include "gui_actions_fw_cosmetics.inc"
#include "gui_actions_fw_audio.inc"
#include "gui_actions_fw_parts.inc"
#include "gui_actions_fw_fixes.inc"
#include "gui_actions_fw_shapelight.inc"
#include "gui_actions_fw_ux_2.inc"
#include "gui_actions_fw_docs_2.inc"
#include "gui_actions_pt_parity.inc"
#include "gui_actions_layout.inc"
#undef FW_GUI_ACTIONS
};

// Controls the label scan does not read: checkboxes, combos, sliders, text fields, submenus, ID-only buttons, and
// labels a helper or a ?: passes on.
constexpr GuiAction kGuiFieldActions[] = {
    // Gameplay > Gamemode... is the Gamemode panel's registered menu item (PanelMenuItem): it shows the panel title.
    {"gamemode_page.cpp", "Game", "view:navigation"},
    {"materials_window.cpp", "Settings", "view:picks a page or a list"},
    {"materials_window.cpp", "Layers", "view:picks a page or a list"},
    {"play_panel.cpp", "Open game log", "view:opens the game's log file; job:play's result names the log lines"},
    {"play_panel.cpp", "Show the exported file", "view:opens Explorer on the file; job:export's result names it"},
    {"play_panel.cpp", "Copy path", "view:clipboard; job:export's result names the file"},
    {"play_panel.cpp", "Changes since the last Play", "op:play.changes + op:select"},
    {"json_config_card.cpp", "Make my copy...", "op:create"},
    {"arrange_menu.cpp", "Arrange", "view:opens the Arrange popup (mirror, array and scatter take its fields)"},
    {"arrange_menu.cpp", "Advanced", "view:shows the Arrange popup's advanced fields"},
    {"arrange_menu.cpp", "Quest", "view:opens the Quest detail submenu (kind:actor sets each choice)"},
    {"arrange_menu.cpp", "Line up", "op:place"},
    {"arrange_menu.cpp", "Spread out evenly", "op:place"},
    {"arrange_menu.cpp", "Copies in the row", "op:array"},
    {"arrange_menu.cpp", "Step (m)", "op:array"},
    {"arrange_menu.cpp", "Turn per copy (deg)", "op:array"},
    {"arrange_menu.cpp", "How many", "op:scatter + op:array"},
    {"arrange_menu.cpp", "Area radius (m)", "op:scatter"},
    {"arrange_menu.cpp", "Spacing (m)", "op:scatter"},
    {"arrange_menu.cpp", "Seed", "op:scatter"},
    {"arrange_menu.cpp", "Size range", "op:scatter"},
    {"arrange_menu.cpp", "Pieces round the turn", "op:mirror"},
    {"menus.cpp", "Arrange", "view:opens the Arrange menu"},
    {"editors/core_editors.cpp", "##new_name", "op:set_fields"},
    {"editors/core_editors.cpp", "Slide offset (m)", "op:mover.make"},
    {"editors/core_editors.cpp", "Turn (degrees)", "op:mover.make"},
    {"editors/blockout_editor.cpp", "Reset size", "op:blockout.set"},
    {"prefab_ui.cpp", "Make it move", "op:mover.make"},
    {"graph_panel.cpp", "##find", "read:script"},
    {"graph_panel.cpp", "##xyz", "op:graph.set_literal"},
    {"home_page.cpp", "##map_name", "job:new_project"},
    {"home_page.cpp", "##template_name_field", "job:save_template"},
    {"inspect_draw.cpp", "Other", "op:set_fields"},
    {"material_list.cpp", "Copy", "op:material.create"},
    {"material_list.cpp", "Export file...", "op:material.file"},
    {"material_list.cpp", "Select what uses it", "op:select"},
    {"material_list.cpp", "Duplicate asset", "op:resource.duplicate"},
    {"material_panel.cpp", "Only the selected object", "op:material.set"},
    {"new_project_wizard.cpp", "Import a model", "view:the user creates projects"},
    {"new_project_wizard.cpp", "Make a game mode", "view:the user creates projects"},
    {"new_project_wizard.cpp", "Place kits", "view:the user creates projects"},
    {"new_project_wizard.cpp", "Name", "view:the user creates projects"},
    {"new_project_wizard.cpp", "How to play", "view:the user creates projects"},
    {"new_project_wizard.cpp", "Game mode", "view:the user creates projects"},
    {"new_project_wizard.cpp", "Parent level", "view:the user creates projects"},
    {"new_project_wizard.cpp", "Load inside", "view:the user creates projects"},
    {"new_project_wizard.cpp", "Replaces", "view:the user creates projects"},
    {"new_project_wizard.cpp", "Copy suffix", "view:the user creates projects"},
    {"console_panel.cpp", "Follow", "view:keeps the Console scrolled to the newest line"},
    {"library_part.cpp", "Import", "job:import_model"},
    {"scene_part.cpp", "##scene_search", "view:filters a list"},
    {"materials_window.cpp", "Paint", "view:opens the Materials window"},
    {"settings_window.cpp", "Start options of this map", "op:level.set"},
    // Wave 7: each UI packet's rows, in its own file (WAVE7 5.3 item 5).
#define W7_GUI_FIELD_ACTIONS
#include "gui_actions_w7_screens.inc"
#include "gui_actions_w7_why.inc"
#include "gui_actions_w7_models.inc"
#include "gui_actions_w7_ndk.inc"
#include "gui_actions_w7_share.inc"
#include "gui_actions_w7_view_tools.inc"
#include "gui_actions_w7_view_debug.inc"
#include "gui_actions_w7_gameplay.inc"
#include "gui_actions_w7_heal.inc"
#include "gui_actions_w7_select.inc"
#include "gui_actions_w7_vars.inc"
#include "gui_actions_w7_nav.inc"
#include "gui_actions_w7_buttons.inc"
#include "gui_actions_w7_kit.inc"
#include "gui_actions_w7_func.inc"
#undef W7_GUI_FIELD_ACTIONS
#define FW_GUI_FIELD_ACTIONS
#include "gui_actions_fw_origin.inc"
#include "gui_actions_fw_r_probe.inc"
#include "gui_actions_fw_r_audio.inc"
#include "gui_actions_fw_r_surf.inc"
#include "gui_actions_fw_r_nav.inc"
#include "gui_actions_fw_kiosk.inc"
#include "gui_actions_fw_needs.inc"
#include "gui_actions_fw_volumes.inc"
#include "gui_actions_fw_files.inc"
#include "gui_actions_fw_values.inc"
#include "gui_actions_fw_nogame.inc"
#include "gui_actions_fw_port_a.inc"
#include "gui_actions_fw_port_b.inc"
#include "gui_actions_fw_ux_1.inc"
#include "gui_actions_fw_docs_1.inc"
#include "gui_actions_fw_materials.inc"
#include "gui_actions_fw_models.inc"
#include "gui_actions_fw_guide.inc"
#include "gui_actions_fw_tubes.inc"
#include "gui_actions_fw_screens3.inc"
#include "gui_actions_fw_cosmetics.inc"
#include "gui_actions_fw_audio.inc"
#include "gui_actions_fw_parts.inc"
#include "gui_actions_fw_fixes.inc"
#include "gui_actions_fw_shapelight.inc"
#include "gui_actions_fw_ux_2.inc"
#include "gui_actions_fw_docs_2.inc"
#include "gui_actions_pt_parity.inc"
#undef FW_GUI_FIELD_ACTIONS
};

std::string_view trimmed(std::string_view s) {
    while (!s.empty() && s.front() == ' ') s.remove_prefix(1);
    while (!s.empty() && s.back() == ' ') s.remove_suffix(1);
    return s;
}

// The label each literal-labelled widget is scanned by: the text before "##", trimmed, with adjacent literals
// concatenated and leading ICON_ glyph macros skipped. A widget with no visible text is scanned by its ID instead:
// the "##" part, or the glyph macro names when the glyph is the whole label. A label-forwarding helper (*_combo,
// *_button, pick_ball_look) is scanned by its first literal argument. A `cond ? "A" : "B"` label is scanned as both.
std::vector<std::string> scanned_labels(std::string_view text) {
    // The brace ends its line: ui_inventory_tests reads {"a", "b", "c" in this file as an action row.
    static constexpr std::string_view kCalls[] = {
        "Button(", "MenuItem(", "Checkbox(", "Combo(", "_combo(", "_button(", "pick_ball_look("};
    static constexpr std::string_view kLabelHelpers[] = {
        "_combo(", "_button(", "pick_ball_look("};
    const auto skip_space = [&](std::size_t i) {
        while (i < text.size() && (text[i] == ' ' || text[i] == '\n' || text[i] == '\r')) ++i;
        return i;
    };
    static constexpr std::string_view kLabelWrappers[] = {
        "label", "gated_label", "shown_text"};
    // Past `kit::label(` and the like: a wrapper that shows its literal argument leaves the control scanned by it.
    const auto past_label_wrapper = [&](std::size_t i) {
        std::size_t end = i, segment = i;
        for (; end < text.size() && (std::isalnum(static_cast<unsigned char>(text[end])) || text[end] == '_' || text[end] == ':'); ++end)
            if (text[end] == ':') segment = end + 1;
        if (end == text.size() || text[end] != '(') return i;
        const std::string_view name = text.substr(segment, end - segment);
        return std::ranges::find(kLabelWrappers, name) != std::end(kLabelWrappers) ? skip_space(end + 1) : i;
    };
    const auto label_at = [&](std::size_t from_arg) -> std::optional<std::string> {
        std::size_t i = past_label_wrapper(from_arg);
        std::string icons;
        while (text.substr(i).starts_with("ICON_")) {
            const std::size_t from = i;
            while (i < text.size() && (std::isalnum(static_cast<unsigned char>(text[i])) || text[i] == '_')) ++i;
            if (!icons.empty()) icons += ' ';
            icons += text.substr(from, i - from);
            i = skip_space(i);
        }
        if (i >= text.size() || text[i] != '"') {
            if (!icons.empty() && i < text.size() && (text[i] == ',' || text[i] == ')' || text[i] == ':')) return icons;
            return std::nullopt;
        }
        ++i;
        std::string label;
        for (;;) {
            while (i < text.size() && text[i] != '"') {
                if (text[i] == '\\' && i + 1 < text.size()) ++i;
                label += text[i++];
            }
            const std::size_t next = skip_space(i + 1);
            if (next >= text.size() || text[next] != '"') break;
            i = next + 1;
        }
        const std::size_t id = label.find("##");
        const std::string_view visible = trimmed(std::string_view(label).substr(0, id));
        if (!visible.empty()) return std::string(visible);
        if (id != std::string::npos) return label.substr(id);
        if (!icons.empty()) return icons;
        return std::nullopt;
    };
    // Past the ',' that ends the argument starting at `i`; npos at the call's closing ')'.
    const auto next_argument = [&](std::size_t i) -> std::size_t {
        for (int depth = 0; i < text.size(); ++i) {
            const char c = text[i];
            if (c == '"') {
                for (++i; i < text.size() && text[i] != '"'; ++i)
                    if (text[i] == '\\') ++i;
            } else if (c == '(' || c == '[' || c == '{') {
                ++depth;
            } else if (c == ')' || c == ']' || c == '}') {
                if (depth-- == 0) return std::string_view::npos;
            } else if (c == ',' && depth == 0) {
                return i + 1;
            }
        }
        return std::string_view::npos;
    };
    // The first of `stops` at the argument's own depth, from `i`; npos at the ',' or ')' that ends the argument.
    const auto top_level = [&](std::size_t i, std::string_view stops) -> std::size_t {
        for (int depth = 0; i < text.size(); ++i) {
            const char c = text[i];
            if (c == '"') {
                for (++i; i < text.size() && text[i] != '"'; ++i)
                    if (text[i] == '\\') ++i;
            } else if (text.substr(i).starts_with("::")) {
                ++i;
            } else if (c == '(' || c == '[' || c == '{') {
                ++depth;
            } else if (c == ')' || c == ']' || c == '}') {
                if (depth-- == 0) return std::string_view::npos;
            } else if (depth == 0 && stops.find(c) != std::string_view::npos) {
                return c == ',' ? std::string_view::npos : i;
            }
        }
        return std::string_view::npos;
    };
    // A first argument `cond ? "A" : "B"` shows either label, so the control is scanned by both.
    const auto choice_labels = [&](std::size_t i, std::vector<std::string>& out) {
        i = past_label_wrapper(i);
        const std::size_t question = top_level(i, "?,");
        if (question == std::string_view::npos) return;
        const std::size_t colon = top_level(question + 1, ":,");
        if (colon == std::string_view::npos) return;
        for (const std::size_t branch : {question + 1, colon + 1})
            if (std::optional<std::string> label = label_at(skip_space(branch))) out.push_back(std::move(*label));
    };
    std::vector<std::string> labels;
    for (const std::string_view call : kCalls) {
        const bool helper = std::ranges::find(kLabelHelpers, call) != std::end(kLabelHelpers);
        for (std::size_t at = text.find(call); at != std::string_view::npos; at = text.find(call, at + 1)) {
            std::size_t arg = at + call.size();
            std::optional<std::string> label = label_at(skip_space(arg));
            while (helper && !label && (arg = next_argument(arg)) != std::string_view::npos) label = label_at(skip_space(arg));
            if (label)
                labels.push_back(std::move(*label));
            else
                choice_labels(skip_space(at + call.size()), labels);
        }
    }
    return labels;
}

// Whether `text` holds a string literal a control would show as `label`: its text before "##", trimmed, or for a
// "##id" label its "##" part.
bool has_label_literal(std::string_view text, std::string_view label) {
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (text.substr(i).starts_with("'\"'") || text.substr(i).starts_with("'\\\"'")) {
            i += 2;
            continue;
        }
        if (text[i] != '"') continue;
        std::string literal;
        for (++i; i < text.size() && text[i] != '"'; ++i) {
            if (text[i] == '\\' && i + 1 < text.size()) ++i;
            literal += text[i];
        }
        const std::size_t id = literal.find("##");
        if (label == trimmed(std::string_view(literal).substr(0, id))) return true;
        if (id != std::string::npos && label == std::string_view(literal).substr(id)) return true;
    }
    return false;
}

}  // namespace

// Commands registered without the enum (command_hooks.hpp). Each registration in `text`, as the name of its variable
// followed by its string literals up to the fifth: id, menu, label, shortcut, parity. A row with fewer than five
// does not spell them out.
std::vector<std::vector<std::string>> ext_command_texts(std::string_view text) {
    constexpr std::string_view kType = "ExtCommandRegistration";
    const auto is_name = [](char c) { return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_'; };
    std::vector<std::vector<std::string>> rows;
    for (std::size_t at = text.find(kType); at != std::string_view::npos; at = text.find(kType, at + 1)) {
        std::size_t i = at + kType.size();
        const std::size_t gap = i;
        while (i < text.size() && std::isspace(static_cast<unsigned char>(text[i])) != 0) ++i;
        const std::size_t name = i;
        while (i < text.size() && is_name(text[i])) ++i;
        if (name == gap || i == name) continue;   // the type's own declaration, or its constructor
        std::vector<std::string> row{std::string(text.substr(name, i - name))};
        while (i < text.size() && std::isspace(static_cast<unsigned char>(text[i])) != 0) ++i;
        if (i == text.size() || (text[i] != '{' && text[i] != '(')) continue;
        for (; i < text.size() && text[i] != ';' && row.size() < 6; ++i) {
            if (text[i] != '"') continue;
            std::string literal;
            for (++i; i < text.size() && text[i] != '"'; ++i) {
                if (text[i] == '\\' && i + 1 < text.size()) ++i;
                literal.push_back(text[i]);
            }
            row.push_back(std::move(literal));
        }
        rows.push_back(std::move(row));
    }
    return rows;
}

// One line per registration that does not spell its texts out, repeats an id, or names a parity path that is not
// registered ("gap:" included: a new command ships reachable).
static void ext_command_gaps(const GuiSource& source, std::set<std::string>& ids, std::vector<std::string>& gaps) {
    for (const std::vector<std::string>& row : ext_command_texts(source.text)) {
        if (row.size() < 6) {
            gaps.push_back(source.file + " " + row[0] + ": a command spells its id, menu, label, shortcut and parity as literals");
            continue;
        }
        const std::string where = source.file + " \"" + row[3] + "\"";
        if (!ids.insert(row[1]).second) gaps.push_back(where + ": the command id " + row[1] + " is registered twice");
        if (g_mutant_ext_parity_unchecked) continue;
        if (row[5].starts_with("gap:") || !parity_path_registered(row[5])) gaps.push_back(where + ": maps to " + row[5] + ", which is not registered");
    }
}

bool g_mutant_parity_drops_copy_button = false;
bool g_mutant_parity_drops_volumetric_rows = false;
bool g_mutant_parity_drops_arrange_rows = false;

std::vector<std::string> gui_action_gaps(const std::vector<GuiSource>& sources) {
    std::vector<std::string> gaps;
    std::vector<bool> seen(std::size(kGuiActions), false);
    for (const GuiSource& source : sources) {
        for (const std::string& label : scanned_labels(source.text)) {
            const auto row = std::ranges::find_if(kGuiActions, [&](const GuiAction& a) {
                return a.file == source.file && a.label == label && !(g_mutant_parity_drops_copy_button && a.label == "Copy this button") &&
                       !(g_mutant_parity_drops_volumetric_rows && a.file == "volumetric_light_ui.cpp") &&
                       !(g_mutant_parity_drops_arrange_rows && a.file == "arrange_menu.cpp");
            });
            if (row == std::end(kGuiActions)) {
                gaps.push_back(source.file + " \"" + label + "\": no agent mapping");
                continue;
            }
            seen[static_cast<std::size_t>(row - std::begin(kGuiActions))] = true;
        }
    }
    const auto check_targets = [&](const GuiAction& a) {
        std::string_view rest = a.path;
        while (!rest.empty()) {
            const std::size_t plus = rest.find(" + ");
            const std::string_view target = trimmed(rest.substr(0, plus));
            rest = plus == std::string_view::npos ? std::string_view{} : rest.substr(plus + 3);
            if (!parity_path_registered(target))
                gaps.push_back(std::string(a.file) + " \"" + std::string(a.label) + "\": maps to " + std::string(target) + ", which is not registered");
        }
    };
    for (std::size_t i = 0; i < std::size(kGuiActions); ++i) {
        if (!seen[i]) gaps.push_back(std::string(kGuiActions[i].file) + " \"" + std::string(kGuiActions[i].label) + "\": stale row, no such button any more");
        check_targets(kGuiActions[i]);
    }
    for (const GuiAction& a : kGuiFieldActions) {
        const auto source = std::ranges::find(sources, a.file, &GuiSource::file);
        if (source == sources.end() || !has_label_literal(source->text, a.label))
            gaps.push_back(std::string(a.file) + " \"" + std::string(a.label) + "\": stale row, no such control any more");
        check_targets(a);
    }
    std::set<std::string> command_ids;
    for (const GuiSource& source : sources) ext_command_gaps(source, command_ids, gaps);
    // Add rows registered by FW packets (2.0 item 1): refused rows, and parity paths nothing registers.
    for (std::string& refused : ::echo::shell::add_row_errors()) gaps.push_back(std::move(refused));
    for (const ::echo::shell::AddRow& row : ::echo::shell::registered_add_rows())
        if (!parity_path_registered(row.parity_path))
            gaps.push_back("add." + std::string(row.key) + ": maps to " + std::string(row.parity_path) + ", which is not registered");
    return gaps;
}

std::vector<std::string> gui_open_actions() {
    std::vector<std::string> open;
    for (const std::span<const GuiAction> table : {std::span<const GuiAction>(kGuiActions), std::span<const GuiAction>(kGuiFieldActions)})
        for (const GuiAction& a : table)
            if (a.path.starts_with("gap:")) open.push_back(std::string(a.file) + " \"" + std::string(a.label) + "\": " + std::string(a.path.substr(4)));
    return open;
}

}  // namespace echo::agent
