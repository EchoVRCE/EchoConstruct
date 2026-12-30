#pragma once

#include <filesystem>
#include <functional>
#include <optional>
#include <span>
#include <ui/probe_fit.hpp>
#include <string>
#include <string_view>

#include <imgui.h>

#include "shell.hpp"
#include "user_intent.hpp"

namespace echo::ui {
struct BackdropChoice;
}

namespace echo::script {
struct ToolchainReport;
}

namespace echo::shell {

// Every action a menu item, context menu or key can run. The menus, the keymap and the menu
// selftest all read the one table in keymap.cpp, so a shortcut shown in a menu is the key that
// runs it and the selftest runs exactly what the menus offer.
enum class Command : u8 {
    NewFromTemplate, OpenProject, Save, SaveAs, Export, Play, Exit,
    Undo, Redo, Cut, Copy, Paste, Duplicate, Delete, SelectAll, Deselect,
    FrameSelection, ShowVolumes, ResetLayout, MoveTool, RotateTool, ScaleTool,
    Shortcuts, Setup, About, UserGuide,
    AddSpawnBlue, AddSpawnOrange, AddSpawnSpectator, AddSpawnSocial, AddTriggerVolume, AddTeleport,
    BakeLighting, BakeLightingPreview, FitReflectionProbes, ShowStaleLighting, CycleVisibility,
    OpenCommandSearch, OpenAdd, ModeBuild, ModeLight, ModeScript, ModeScreens, ModeGamemode, ModePublish, OpenPreferences,
    ViewTop, ViewFront, ViewSide, ViewPerspective, HideSelection, IsolateSelection, ShowAll, LockSelection, SelectSimilar,
    FindReplace, PlacementOptions, FaceMode, PreviewBakedOnly, SaveAsTemplate, CopyDiagnostics,
    SaveVersion, Versions,
    SolveLighting, StopLightingSolve, SelectTool,
    Count
};

struct CommandInfo {
    Command       id{};
    const char*   label{};      // menu text
    const char*   icon{};
    const char*   text_key{};   // ui_text key for the tooltip; its shortcut column equals `shortcut`
    const char*   shortcut{};   // "" when the command has no key
    ImGuiKeyChord chord{};      // 0: no key
    ImGuiKeyChord chord2{};     // a second key for the same command (Ctrl+Shift+Z), else 0
};

// keymap.cpp
std::span<const CommandInfo> command_table();
inline constexpr const char* kViewMenuName = "View";   // the menu bar menu that lists every panel by its title

const CommandInfo&           command_info(Command);
void                         handle_shortcuts(Shell&);
void                         run_late_commands(Shell&);   // what handle_shortcuts kept for the end of this frame
// The key that runs `id` now: the user's binding (Preferences > Keys) when there is one, else the table's.
ImGuiKeyChord                command_chord(Command);
// Its text for menus, the palette and the shortcuts sheet ("" for none). Rebuilt only when the binding changes.
const char*                  command_shortcut_text(Command);

// menus.cpp
// False whenever command_unavailable_reason (edit_gate.hpp) gives a reason; run_command then returns at once.
bool command_enabled(Shell&, Command);
// Why a toolbar, palette row or menu item for `id` is off: the action-layer gate's reason, else `fallback`.
const char* command_off_reason(const Shell&, Command, const char* fallback = nullptr);
bool menus6_mutant(std::string_view arm);
// ER-18: once a stock survey for Add Button (screen = false) or New screen found nothing to copy in these game
// files, the item is off with this reason instead of surveying and refusing again. Null while it may run.
const char* stock_survey_off_reason(Shell&, bool screen);
// PF-04: the Quest badge on the item just drawn (a dot, and the verdict in plain words on hover), when its
// ui_text key has one in quest_feature_badges().
void        quest_badge_after_item(const char* text_key);
// vis_zones_panel.cpp: the Culling zones panel's first line (UX-16); null under "zones-no-banner".
const char* culling_zones_banner();
// drawer_strip.cpp: the Script drawer offers File Editor (raw game files) only with Settings' advanced fields on.
bool        drawer_offers_file_editor(const Shell&);
// Why a command the gate lets through is still greyed (nothing selected, nothing to undo), in user words for its
// tooltip (ER-08); empty while the command is enabled or the gate holds it. Menus6 arm "reasonless": always empty.
std::string command_state_reason(Shell&, Command);
// The command as a menu item: its icon, label, shortcut, check mark and enabled state.
void draw_command_item(Shell&, Command);
// The Visibility modes and layer switches, shared by View > Visibility and the toolbar's popup (menus.cpp).
void draw_visibility_items(Shell&);
// Every frame-loop caller uses this form; it refuses Command::SolveLighting, which needs the user's own intent.
void run_command(Shell&, Command);
// The menus, the shortcut dispatcher and the palette pass the intent their input minted this frame.
void run_command(Shell&, Command, const UserIntent&);
void draw_menu_bar(Shell&);
// The menu bar's parts, for the new frame's app menu: the windows its items open (every frame), and File...Help.
void draw_menu_windows(Shell&);
void request_save_v02_copy();   // asks for the folder; draw_menu_windows draws it
void draw_main_menus(Shell&);
// Gameplay's Add button, New screen and Insert stock kiosk items; the Screens toolbar's Add menu shares them.
void draw_screen_add_items(Shell&);
void request_add_button(Shell&, Vec3 point);   // Add Button's copy of a stock button at `point` (surveys first, on a worker)
void draw_edit_context_items(Shell&);           // Cut, Copy, Paste, Duplicate, Delete
// mesh_export_ui.cpp: Export mesh for the selected props. The file dialog opens in <project folder>/exports.
void export_selected_meshes(Shell&, bool keep_position);   // with the Every LOD choice the menu and Inspector share
void export_whole_objects(Shell&);                         // the selected objects and all their child objects in one file
// "Export mesh" > At the origin..., With world position..., Whole object as one model..., One model > <each model>
void draw_export_mesh_menu(Shell&);
void draw_export_mesh_controls(Shell&);   // the Inspector's buttons, their boxes and the object's model list
// Item centres from the last frame that drew them, for --selftest-export-mesh's clicks.
struct MeshExportClickTargets {
    std::optional<ImVec2> inspector_button;
    ImVec4                inspector_clip{};   // the visible part of the button's window: min x, min y, max x, max y
    std::optional<ImVec2> menu;               // the closed "Export mesh" menu item
    std::optional<ImVec2> menu_at_origin;     // its "At the origin..." item
    bool                  scroll_to_button{};   // set by the selftest: the Inspector scrolls the button into view once
};
MeshExportClickTargets& mesh_export_click_targets();
// `surface`: the point under the right click, where the menu's Add Light puts a light.
void open_viewport_context_menu(std::optional<Vec3> surface, std::optional<ui::SurfaceHit> hit);
void draw_viewport_context_menu(Shell&);
// "Add Light" > Point light, Spot light, Sun: the light lands over `surface`, else over the view's centre.
void draw_add_light_menu(Shell&, std::optional<Vec3> surface);

// content_panel.cpp: the Lights row's placement, shared by the Add Light menus.
std::optional<ui::SurfaceHit> viewport_hit_at(const Shell&, ImVec2 pixel);   // none on the sky
Vec3 viewport_surface_at(const Shell&, ImVec2 pixel);   // the first surface under a viewport image pixel
Vec3 viewport_centre_surface(const Shell&);
bool level_has_sun(const Shell&);
void add_light_on_surface(Shell&, LightKind, Vec3 surface);   // 2 m above it (a sun over the level), selected
void draw_hierarchy_space_menu(Shell&);         // attached to the last item: the Hierarchy's empty space
void draw_add_spawn_menu(Shell&);               // "Add Spawn Point" > Blue, Orange, Spectator, Social
void draw_add_objective_menu(Shell&, std::optional<Vec3> surface);   // "Add Combat Objective": capture point, payload, track point

// The toolbar's Build & Play code sets these; File > Export and Play call them.
struct BuildHooks {
    std::function<void(Shell&)> start_export;
    std::function<void(Shell&)> start_play;
};
BuildHooks& build_hooks();

// project_menu.cpp
enum class UnsavedChoice : u8 { Save, DontSave, Cancel };
enum class StockChoice : u8 { Replace, SaveCopy, Cancel };   // Export over a stock level
enum class QuestScriptsChoice : u8 { GetTools, Without, Cancel };   // a Quest export that can't take the map's scripts along
enum class ExportedChoice : u8 { Replace, KeepBoth, Cancel };   // an export where another map's lies

// Native dialogs in the app; the menu selftest answers them from a script.
struct ProjectPrompts {
    std::function<std::filesystem::path(bool save, const std::string& suggested_name)> choose_file;
    std::function<UnsavedChoice(const std::string& project)>                          ask_unsaved;
    std::function<bool(const std::string& question)>                                  ask_recover;
    std::function<bool(const std::string& name)>                                      ask_discard;   // confirms Discard at recovery
    std::function<StockChoice(const std::string& question, bool offer_copy)>           ask_replace_stock;   // Export over a stock level
    std::function<std::filesystem::path(const std::string& suggested_name)>           choose_export_file;   // unset: native dialog
    std::function<std::filesystem::path(const std::string& suggested_name)>           choose_mesh_file;     // Export mesh; unset: native dialog
    // `list`: the files, a line each. nullopt: nobody was there to ask, so it is asked again next time.
    std::function<std::optional<bool>(const std::string& question, const std::string& list)> ask_use_files;
    std::function<bool(const std::string& question, bool play)>                       ask_scripts_by_others;   // false: not now
    // A saved map has a newer autosave. true: open the autosave; false: the saved map; nullopt: nobody was there to ask.
    std::function<std::optional<bool>(const std::string& question)>                   ask_autosave;
    std::function<QuestScriptsChoice(const std::string& question, bool offer_tools)>  ask_quest_scripts;
    std::function<ExportedChoice(const std::string& question)>                        ask_replace_exported;
};
ProjectPrompts& project_prompts();
// Selftests and benches have no one at the screen: every prompt takes the answer that changes nothing
// (Cancel, Don't Save, keep the autosave) and prints it, so no run can wait on a modal box.
void install_noninteractive_prompts();

struct LevelTemplate {
    const char* stem;
    const char* title;
    const char* description;
    const char* suggested_name;
};
std::span<const LevelTemplate> level_templates();
// The name every lighting text uses for a level: a template's title, else its roster name, never a hash.
std::string level_display_name(std::string_view level);
// "Arena", "Combat", "Lobby", "Tutorial" or "Menu"; empty for a level only the game knows a use for.
std::string_view level_kind(std::string_view level);

// The unsaved-changes guard: Save, Don't Save or Cancel. True when the caller may go ahead. A save that has to wait for a
// picture answers false, and calls `again` once the map is saved.
bool resolve_unsaved(Shell&, std::function<void(Shell&)> again = {});
void request_exit(Shell&);
void open_new_map_window();
bool new_map_window_open();
// The new-map window at one of its three starts. `pick` preselects a template key (Blank), a game level's stem
// (GameLevelCopy) or a map file (MapCopy); empty or unusable, the page's default.
enum class NewMapStart : u8 { Blank, GameLevelCopy, MapCopy };
void        open_new_map_wizard(Shell&, NewMapStart, std::string_view pick = {});
void draw_new_map_wizard(Shell&);   // new_project_wizard.cpp
// --selftest-new-map: opens File > New Map and presses Create with a real mouse click. `frame` draws
// one whole frame; `click` delivers a left click at a point in the window's client coordinates
// through the window's own message queue, the way a person's click arrives.
struct NewMapClickHooks {
    std::function<bool()>             frame;
    std::function<void(float, float)> click;
    std::function<void(const std::string&)> shot;   // with --shots: a PNG of the next frame, under that name
};
int  run_new_map_click_selftest(Shell&, const NewMapClickHooks&);
Status new_from_template(Shell&, std::string_view stem, std::string_view map_name);
// Runs `make`, which opens a level and turns it into a new map; the views follow once, with the finished map.
Status make_new_map(Shell&, const std::function<Status()>& make);
// W6-NEWMAP defines it in new_project_wizard.cpp by factoring the window's Create; the agent's content.new_project calls it.
Status create_new_map(Shell&, std::string_view from /* "blank:<key>" | "starter:<key>" | "mine:<name>" | "level:<stem>" */, std::string_view name,
                      const ui::BackdropChoice* backdrop = nullptr /* unset: a blank has none, a copied level keeps its own */);
// Opens a copy of one of the user's maps, saved in a folder of its own. `name` gets a number when it is taken.
Status copy_own_map(Shell&, const std::filesystem::path& source, std::string_view name);
void draw_project_windows(Shell&);   // New Map, Keyboard Shortcuts, About; also runs the autosave timer
void open_shortcuts_window();
void open_about_window();
void draw_level_name_field(Shell&);
void focus_level_name_field();   // the Issues panel's Go to: the field takes the keyboard next frame
std::string default_map_name(Shell&);   // what Export uses when the Level name is empty
std::string refuse_map_name(Shell&, std::string_view name);   // "" when usable, else why not

// Crash recovery: every unsaved change is autosaved on a timer; the next start offers it back.
Status autosave_now(Shell&);
void autosave_tick(Shell&);   // schedules the autosave and writes it on a worker; drops it once the document reads saved again
void wait_for_autosave(Shell&);   // finishes a background autosave still writing; every save, discard and close calls it first
std::string autosaved_at(const std::filesystem::path& autosave);   // the local time it was written, as the recovery question words it
// The menu selftest's must-fails: autosave-over-project, recovery-unoffered, stock-silent, copy-keeps-stock.
void set_autosave_mutant(std::string_view arm);
bool autosave_mutant(std::string_view arm);
void offer_recovery(Shell&);
// On the first start that keeps track of whose files are whose: the maps in the recent list, and everything in the
// editor's own folders, are the user's.
void note_projects_from_before(const Settings&);
std::filesystem::path autosave_file(Shell&);   // where autosave_now writes the open document
// Opens `autosave` without asking, as Recover does; `project` empty: the map was never saved.
Status recover_autosave_now(Shell&, const std::filesystem::path& autosave, const std::filesystem::path& project);
void discard_autosave(Shell&);
std::filesystem::path untitled_project_path(Shell&);
void set_recovery_folder(std::filesystem::path);   // default <app data>\Recovery
std::filesystem::path recovery_folder();

// TEST-ONLY: every per-user settings file (echo_editor.ini, echo_editor_play.ini) is kept in `folder`
// instead of <app data>; {} restores the real folder. A selftest or bench run must call
// this before settings are first read, or it starts from, and saves into, a real user's settings.
void set_settings_root(std::filesystem::path folder);
// first_run.cpp: the setup wizard (F1). It opens by itself while there is no game data.
bool needs_first_run(const Shell&);
// At start, before the corpus is applied: an unfinished copy under the editor's folder is not opened;
// setup explains why and finishes it.
void drop_unfinished_corpus(Shell&);
void open_first_run();
void open_first_run_at_toolchain();   // straight to the script compiler page
// Settings' extract folder row: where extracted game data goes, with moving the current copy there.
void draw_extract_folder_setting(Shell&);
void load_cdn_publish_settings_once();   // Publish to CDN's settings, read by Settings before the page opens
void draw_first_run(Shell&);

// toolchain_ui.cpp: the script compiler. Checked in the background on every launch and on "Check
// again"; shown in the status bar, in Settings and on setup's compiler page, with the consented install.
void start_toolchain_check();
const script::ToolchainReport* toolchain_report();   // null until the first check finishes
void draw_toolchain_section();
void show_script_tools();   // settings_window.cpp: Settings > Game opens with the script tools' details shown
float draw_toolchain_status_item(float right_edge);   // status bar; ends at `right_edge`, returns where it starts
// proof_census_ui.cpp: the background check of the game's scripts (the proof ledger), started once a
// compiler is ready; its status bar item ends at `right_edge`, and a click stops or resumes it.
void draw_proof_census_status_item(const Shell&, float right_edge);
// At start, with game data present: setup's compiler page opens once if the check finds no compiler
// (unless the user turned that off on the page).
// The SCR.TOOLCHAIN.MISSING fix: shows the compiler page, checks again and, if still missing, asks to install.
void open_toolchain_install();
void arm_toolchain_prompt();
bool take_toolchain_prompt();
void draw_toolchain_startup_option();
void stop_toolchain_install();   // the app calls it before returning from run
int  run_first_run_selftest(Shell&, const std::string& stem, const std::string& map_name);

}  // namespace echo::shell
