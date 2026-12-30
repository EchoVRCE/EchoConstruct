#pragma once

#include <array>
#include <filesystem>
#include <iosfwd>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <ui/names.hpp>

#include <imgui.h>
#include "ui_mode.hpp"

#include <echo/renderer/camera.hpp>
#include <echo/renderer/preview.hpp>
#include <ui/bake_job.hpp>
#include <ui/console_log.hpp>
#include <ui/controller.hpp>
#include <ui/material_recipe.hpp>
#include <ui/gizmo_model.hpp>
#include <ui/session.hpp>
#include <ui/views.hpp>

namespace echo::shell {

enum class Tool : u8 { Move, Rotate, Scale, Select };
enum class LogLevel : u8 { Info, Warning, Error, Success };

struct LogLine {
    LogLevel         level{LogLevel::Info};
    std::string      text;
    std::string_view source{"editor"};   // "editor", "loader", "game" or "guard"; a literal
};

struct HierarchyRow {
    u32         actor{};
    std::string label;
    bool        named{};
};

// What the viewport panel owns between frames. The texture itself lives in app_main, which owns the
// device; the panel only reports the size it wants and receives the ImGui texture id to draw.
struct ViewportView {
    render::FlyCamera camera;
    render::FlyCamera drawn_camera;   // what this frame's icons, handles and gizmo projected with; the image renders with it
    f32               orbit_distance{10.f};
    u32               want_width{};
    u32               want_height{};
    ImTextureID       texture{};
    u32               texture_width{};
    u32               texture_height{};
    bool              visible{};
    bool              flying{};
    int               fly_anchor_x{};
    int               fly_anchor_y{};
};

// What the viewport shows (View > Visibility, the toolbar, G cycles them in this order).
enum class ViewMode : u8 {
    InGame,       // the game's frame at rest: no editor layer, outline or gizmo (what a capture always draws)
    Editor,       // the game's frame plus the editor layers switched on in view_layers
    Everything,   // Editor plus the meshes the game does not draw at rest, hatched pink
};
inline constexpr u32 kDefaultViewLayers =
    render::kViewMarkers | render::kViewReflectionProbes | render::kViewLightingVolumes | render::kViewVolumetricLights;

// The boxes around a whole map's lighting areas: the new layout draws them only with View options > Zones.
inline constexpr u32 kZoneLayers = render::kViewReflectionProbes | render::kViewLightingVolumes | render::kViewVolumetricLights;

// View > Gizmos > Labels (UI_GIZMOS §5.6).
enum class GizmoLabels : u8 { HoverAndSelection, All, Off };

// Which panels the default layout opens: Simple for a first map, Full for every panel.
enum class PanelLayout : u8 { Simple, Full };
// The classic window layout or the new frame (top bar, modes, drawer); a change takes effect on restart.
enum class UiFrame : u8 { Classic, New };

inline constexpr u32 kMinAutosaveSeconds = 30;
inline constexpr u32 kMaxAutosaveSeconds = 3600;

struct Settings {
    std::filesystem::path              corpus;
    std::filesystem::path              extract_root;   // the editor's own folder inside the one the user chose; empty: <app data>\corpus
    std::filesystem::path              names;
    std::filesystem::path              roster;        // SR-MAP-ROSTER: parents a project may declare
    std::filesystem::path              level_names;   // recovered level names for display and identity
    std::filesystem::path              recovered_names;   // NameRecovery's ledger: approved object names
    std::filesystem::path              quest_packages;    // File > Open Quest Level's data folder; empty: none chosen
    PanelLayout                        layout{PanelLayout::Full};
    bool                               layout_saved{};    // the settings file named a layout
    std::vector<std::filesystem::path> recent;   // most recent first
    bool                               autosave{true};
    u32                                autosave_seconds{60};   // after the first unsaved change; sooner after many edits
    ViewMode                           view_mode{ViewMode::Editor};
    u32                                view_layers{kDefaultViewLayers};   // render::ViewLayer bits, kViewHiddenInGame never
    bool                               show_backdrop{true};   // the level's own scene meshes; Game View always draws them
    bool                               show_light_shafts{true};   // the volumetric lights' shafts; Game View always draws them
    bool                               dim_layers{false};     // View > Dim inactive layers; off: layers draw as in game
    u32                                gizmo_categories{(1u << ui::kGizmoCategoryCount) - 1};   // UI_GIZMOS §5.8: all on
    GizmoLabels                        gizmo_labels{GizmoLabels::HoverAndSelection};
    f32                                gizmo_size{1.f};       // Icon size, 0.75 to 1.5
    f32                                gizmo_distance{1.f};   // Gizmo distance, 0.5 to 4
    // The new layout's View options. Off: icons near the camera, and the zones of what is selected.
    bool                               all_icons{};
    bool                               all_zones{};
    u32                                zone_layers{};         // which of kZoneLayers it draws; Zones switches them together
    bool                               game_ui{true};         // Game UI canvases; ECHO_NO_GAME_UI=1 forces it off for a run
    UiFrame                            ui_frame{UiFrame::New};
    bool                               ui_frame_chosen{};        // ui_frame_chosen=1: an explicit switch, never migrated
    u32                                settings_version{};       // settings_version; 0: a file from before the key
    UiMode                             ui_mode{UiMode::Build};
    bool                               show_advanced_everywhere{};
    bool                               ask_before_delete{};
    std::array<std::string, kUiModeCount> mode_open;      // per mode, the panel ids open when it was left ("a,b"); empty: its defaults
    std::array<bool, kUiModeCount>        drawer_open{};
};

struct Shell {
    ui::EditorController                     controller;
    render::PreviewPtr renderer;
    Settings                                 settings;
    std::vector<ui::StockLevelEntry>         levels;
    std::unique_ptr<ui::BakeController>      bake;   // bake_ui.cpp; declared after what it refers to
    std::unique_ptr<ui::RecipeCommitQueue>   recipes;   // MATED: every slot's recipe previews and commits; polled every frame

    std::vector<HierarchyRow> rows;             // one per actor, labels resolved once per open
    ui::ActorOutline          outline;          // kind, mesh group and readable label per actor
    bool                      rename_rows{};    // the Library has other titles for the props: name the rows again
    std::size_t               outline_hierarchy{};   // controller hierarchy_rebuilds the outline has seen
    u32                       selected{ui::HierarchyModel::kInvalid};   // actor index, mirrors the primary selection

    Tool tool{Tool::Move};
    bool local_space{};
    bool show_volumes{};   // box-volume handles for every actor, not just the selection
    bool snap{true};
    f32  snap_move{0.25f};
    f32  snap_angle{15.f};
    f32  snap_scale{0.1f};

    ViewportView         viewport;
    ui::CappedLog<LogLine> log;
    u64                  doc_revision{};   // bumped by every open, undo and redo
    u64                  content_revision{};   // as doc_revision, but not for an edit that only moved objects
    // What a cache of shown names keys on: a document edit, or a number written after the name was cached. Both
    // counters only grow, so their sum changes whenever either does.
    u64 shown_revision() const noexcept { return doc_revision + ui::naming_generation(); }
    float                frame_ms{};
    bool                 reset_layout{};
    bool                 hide_progress_counters{};   // selftests that compare screenshots byte for byte
    bool                 quit{};
    bool                 close_after_carry{};   // Exit was chosen while a Save As store carry runs
    std::vector<std::string> exit_carry_warnings;   // what the carry Exit waited for missed; the Closing modal shows it before quitting

    ui::EditorSession& session() { return controller.session(); }
};

void log(Shell&, LogLevel, std::string text, std::string_view source = "editor");
// For a refusal that came without a reason; the log has none either.
inline constexpr const char* kNoReason = "That was not done, and the editor doesn't know why. Save the map, open it again and try once more.";

// A diagnostic's line in the log: Blocking is an Error unless ui::not_an_error (a cancel, nothing to do), then Info.
LogLevel log_level(const Diagnostic&);

// <app data>\<name>, or the test root (set_settings_root): settings are kept per user
// (first_run.cpp). Empty when LOCALAPPDATA is not set; the settings are then not kept.
std::filesystem::path user_settings_file(std::string_view name);
// Points the editor at a game data folder, lists its levels and saves the setting (app_main.cpp).
void use_corpus(Shell&, const std::filesystem::path& corpus);
// Clears the saved game data folder, so the next start opens setup. The session keeps what it has open.
void forget_corpus(Shell&);

// Actions the menus, toolbar and keys share; defined in app_main.cpp.
void open_level(Shell&, const std::string& stem);
void open_quest_level(Shell&, const std::string& quest_level);   // a level of the controller's Quest library (background)
void report_quest_open(Shell&, const Status&);                     // the finished background open's outcome
void open_project_dialog(Shell&);
void open_project(Shell&, const std::filesystem::path&);
void save(Shell&);      // both wait, with the window alive, for a picture still being painted
void save_as(Shell&);
void save_now(Shell&);   // without what is still being painted, for when no frame can be drawn
void tick_store_carries(Shell&);   // every frame: logs what a finished Save As store carry missed
void draw_close_after_carry(Shell&);   // while Exit waits for a store carry: its progress, Quit now and Keep editing
// While Exit waits for a store carry: quits once no carry is pending and no warning of one is left to show. True while
// the Closing modal is up. The modal's draw calls it; it draws nothing itself.
bool settle_close_after_carry(Shell&);
inline bool g_mutant_exit_drops_carry_warning = false;   // must-fail: Exit quits as the carry ends, its warning unseen
inline bool g_mutant_exit_skips_settle = false;          // must-fail: Exit with no carry pending quits without draining its warning
void undo(Shell&);
// material_editor.cpp: polls the recipe queue (every frame, window open or not); Undo asks it first.
void tick_material_editor(Shell&);
bool cancel_pending_recipe(Shell&);
void redo(Shell&);
void select_actor(Shell&, u32 actor);
void frame_level(Shell&);
// File > Import Model (import_dialog.cpp). A non-empty `file` loads at once; `place_when_loaded`
// places it as soon as it has loaded (the --import-place launch flag).
void open_import_dialog(Shell&, const std::filesystem::path& file = {}, bool place_when_loaded = false);
void draw_import_dialog(Shell&);
void draw_import_status(Shell&);   // the unplaced import, atop the Content panel
void tick_assets_panel(Shell&);    // every frame: polls the re-import and drops it on a level or project switch
void shutdown_assets_panel();      // cancels a running re-import and joins its threads
void shutdown_import_dialog();     // cancels a running unwrap and joins its thread
void shutdown_add_button();        // joins a running Add Button survey
const render::FlyCamera& rendered_viewport_camera();   // the camera of the image on screen
void redraw_viewport(Shell&);   // after a renderer change no delta announces (the Hierarchy's eye)
std::string level_title(Shell&);

// The Visibility selector (app_main.cpp). A change is drawn at once and saved with the settings.
const char* view_mode_name(ViewMode);
inline bool in_game_view(const Shell& s) { return s.settings.view_mode == ViewMode::InGame; }
u32  viewport_layers(const Shell&);   // the render::ViewLayer bits the viewport is drawn with
void set_view_mode(Shell&, ViewMode);
void cycle_view_mode(Shell&);
void set_view_layer(Shell&, u32 layer, bool on);
inline bool backdrop_shown(const Shell& s) { return in_game_view(s) || s.settings.show_backdrop; }
void set_backdrop_shown(Shell&, bool on);
inline bool light_shafts_shown(const Shell& s) { return in_game_view(s) || s.settings.show_light_shafts; }
void set_light_shafts_shown(Shell&, bool on);
void set_layers_dimmed(Shell&, bool on);
// One undo step: the backdrop piece is hidden or shown again; export leaves a hidden piece undrawn.
void set_backdrop_piece_hidden(Shell&, model::BackdropPiece, bool hide);
// BACKDEL1: deletes the held backdrop pieces, or `fallback` when none is held (a piece selected by draw alone).
void delete_selected_backdrop(Shell&, std::optional<model::BackdropPiece> fallback = std::nullopt);
void show_every_backdrop_piece(Shell&);
void show_view_layers(Shell&, bool on);   // View > Show all / Show none: the four layers and the backdrop
bool read_view_setting(Settings&, std::string_view key, std::string_view value);   // false: not a view key
void write_view_settings(const Settings&, std::ostream&);
void save_settings(const Shell&);   // writes the settings file now (a gizmo setting changed)

// 2: the new frame is the default (W3-FLIP). Older files wrote ui_frame=classic as the old default, not a choice.
// 3: the one fixed layout; view switches it has no place for go back to normal.
inline constexpr u32 kSettingsVersion = 3;
// Once per settings file: one from before version 2 whose frame is not an explicit choice moves to the new frame.
// Returns whether it moved (that start shows the notice); always leaves the settings at kSettingsVersion.
bool migrate_frame_setting(Settings&, bool settings_existed);
// The frame a start draws: --ui (this run only), else the settings' ui_frame.
UiFrame start_frame(const Settings&, std::string_view ui_flag);
// "New layout": shown once, on the start whose migration moved the user to the new frame.
bool layout_notice_open();
void open_layout_notice();
// The notice's [Switch to Classic]: saved at once, the classic frame returns on the next start.
void switch_to_classic_layout(Shell&);
std::filesystem::path pick_folder(const std::filesystem::path& start);   // the folder dialog; empty: cancelled

// The toolbar's Export and Play buttons (play_panel.cpp). Also polls the running Play every frame, so
// the network guard's events and the game log reach the Console even while the Play panel is closed.
// `hidden_label_w` is how much wider the toolbar before them would be with its labels shown; returns
// whether the labelled toolbar and the labelled buttons fit the row together.
bool draw_play_buttons(Shell&, float hidden_label_w);

// An import is unsaved work to the session, but only an edit since the last open or save is a change
// the user made; this is what the status bar and title report.
bool has_unsaved_edits(Shell&);
// Static world plus per-actor meshes, every placement counted; the preview draws all of them.
u64 triangles_drawn(const Shell&);

}  // namespace echo::shell
