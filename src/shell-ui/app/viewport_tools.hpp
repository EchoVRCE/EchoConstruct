#pragma once

#include <filesystem>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include <imgui.h>

#include <ui/mesh_source.hpp>

#include "shell.hpp"

namespace echo::shell {

// gizmo.cpp: the move / rotate / scale handles on the primary selection, drawn over the viewport
// image at `origin` x `size`. A drag previews through the controller and commits on mouse-up.
void draw_gizmo(Shell&, ImVec2 origin, ImVec2 size);
bool gizmo_hot();            // the pointer is on a handle or a handle is held: a click is not a pick
void cancel_drag(Shell&);    // Escape: the dragged actors go back and nothing is recorded

// viewport_panel.cpp
void frame_selection(Shell&);   // F: the selection, or the whole level when nothing is selected

// face_tool.cpp: face mode, the splitter's face picking, and the Faces panel. T or the toolbar toggles
// it; the first click picks the target prop, later clicks select its faces (Shift adds, Ctrl removes).
bool face_mode(const Shell&);
void toggle_face_mode(Shell&);
void draw_cut_faces(Shell&);   // the tool's rows, for Details (details_faces.cpp)
// Each viewport frame, after its input: the T key, the hover outline and, on `clicked`, the pick.
void face_mode_viewport(Shell&, ImVec2 image_origin, ImVec2 image_size, bool clicked);
// The Faces panel's cut box while it is shown: the prop's pose and the box in its model space. The W/E/R gizmo
// edits it through set_cut_box (model space; the Turn fields follow).
std::optional<std::pair<Trs, Obb>> shown_cut_box(const Shell&);
void set_cut_box(const Obb&);

// measure_tool.cpp: M or the toolbar toggles it; two clicks on geometry give the distance between them,
// drawn over the viewport and written to the console. A click while measuring picks no actor.
bool measure_mode();
void toggle_measure_mode(Shell&);

// vis_zones_panel.cpp. A right click on a visibility zone's middle dot picks the zone; false when there is none.
bool select_zone_under_mouse(Shell&, ImVec2 image_origin);
// Shows what players inside the picked zone can see, and back.
void see_from_zone(Shell&);
bool seen_from_zone(const Shell&);
void measure_viewport(Shell&, ImVec2 image_origin, bool drawable, bool clicked);

// edit_wiring.cpp
void install_edit_ops(Shell&);   // Delete, Duplicate and reparent, from persistence's authoring ops
bool pick_blocked(const Shell&, ActorId);      // hidden or locked in the Hierarchy: a click passes through it
bool move_blocked(const Shell&, ActorId);      // locked in the Hierarchy: the gizmo leaves it where it is
void delete_selection(Shell&);
void duplicate_selection(Shell&);
void add_spawn(Shell&, model::gameplay::Team);
void add_missing_spawns(Shell&);   // the Issues panel's fix for VAL.SPAWN.TEAM_EMPTY
void restore_from_kit(Shell&, const std::string& kit);   // its fix for a missing mode object (ValidationIssue::restores_kit)
void add_teleport(Shell&);         // Gameplay > Add Teleport / Spawn point: orb in front of the camera, destination beside it
void add_trigger_volume(Shell&);   // Gameplay > Add Trigger Volume: in front of the camera, selected

// content_panel.cpp: the Content browser. EditOps::add places through the panel's palette; a
// Content tile dropped on the viewport image lands on the surface under the pointer.
Result<persist::AuthoredCommand> author_content_add(Shell&, const model::Document&, ui::PaletteEntryId, const Trs& at);
Result<std::vector<importers::PaletteChild>> content_children(Shell&, ui::PaletteEntryId, const Trs& at);   // EditOps::palette_children; refuses while a worker reads the level
Result<persist::ActorTemplate> content_stock_template(Shell&, const std::string& level, u64 model);      // EditOps::stock_template
Result<std::optional<std::string>> content_stock_level(Shell&, u64 model);                               // EditOps::stock_level_of
std::optional<persist::StockTableState> content_stock_table(Shell&, std::string_view type_name);         // persist::set_stock_table_lookup
bool content_index_ready(Shell&);   // starts the index if needed and takes a finished build; true once the palette is read
std::string content_index_problem();   // once content_index_ready: why the palette could not be read, or empty
Result<persist::ActorTemplate> content_template(ui::PaletteEntryId);                                     // EditOps::palette_template
Result<persist::ActorTemplate> content_grab_donor(const model::Actor& actor);                        // EditOps::grab_donor
Result<persist::SourceLevel> content_source(ui::PaletteEntryId);                                   // EditOps::palette_source
void accept_content_drop(Shell&, ImVec2 image_origin);   // right after the viewport image item
// A prop of a level not read yet waits for a worker to read it; the map holds nothing of it until it is placed whole.
void draw_props_being_read(Shell&, ImVec2 image_origin);   // a box where each one goes
bool queue_paste(Shell&);            // pastes again once the copied objects' level is read; false while the Library is still being made
bool prop_is_last_edit(Shell&);      // one waits and no newer edit has come: Undo drops it
bool cancel_placing_prop(Shell&);    // drops it; false when there is none
void accept_asset_drop(Shell&, ImVec2 image_origin);     // the Assets panel's imported models, beside accept_content_drop
Vec3 viewport_surface_under(const Shell&, f32 x, f32 y);  // the Content drop's surface snap at a viewport image pixel
void queue_content_place(std::string spec);   // --place <level>/<model hex>, once the index is ready
void start_content_index(Shell&);   // reads the palette cache, or re-indexes in the background when it is stale
const std::vector<importers::PaletteEntry>& content_entries();   // empty until the palette is read
bool content_settled();   // no palette build or thumbnail pending, and the last drawn frame asked for none
// --selftest-content: what the last Content frame drew, and a scroll for the next one to apply.
struct ContentFrameStats {
    std::size_t entries{};              // props shown by the filter
    u32         tiles_drawn{};
    u32         placeholders_drawn{};   // tiles drawn while their picture is still to come
    u32         no_picture_drawn{};     // tiles drawn for props that have no picture (nothing to frame)
    f32         content_ms{};           // the panel's own time that frame, thumbnails included
    f32         scroll_y{};
    f32         scroll_max{};
    f32         page_height{};          // the grid's visible height
    std::string longest_label;          // the longest name drawn, and its centre in client pixels
    ImVec2      longest_label_at{};
    u32         previews_ready{};       // pictures in the preview store, of previews_total props
    u32         previews_total{};
    f32         prerender_ms{};         // making the pictures the store lacked; 0 when none were missing
    f32         store_load_ms{};        // reading the store from disk and uploading it
    std::size_t store_bytes{};          // the store's GPU memory
};
enum class ContentMutant : u8 { None, NoStore, ScrollingNames, StoreUnlocked, StoreFailedDraws, NoInstanceEntries };
void shutdown_content();                      // asks the picture threads to stop and does not wait for them
bool content_stopped();                       // after shutdown_content: they have ended
void shutdown_material();                     // material_panel.cpp: stops its picture thread
void backdrop_material_row(Shell&, model::BackdropPiece, u64 drawn);   // material_panel.cpp: the backdrop card's Material row and Swap...
inline ImVec2 g_backdrop_swap_spot{};                                   // its Swap... button, for the self-test
ui::ViewportAssets* viewport_assets();        // app_main.cpp: the open level's decode sources; null before a level loads

// app_main.cpp: the Material panel's thumbnail atlas, `columns` x `columns` tiles of 128 px.
struct ThumbnailAtlas {
    ImTextureID texture{};
    u32         columns{};
    u32         tiles{};
};
ThumbnailAtlas        thumbnail_atlas();
inline constexpr u32  kMaterialThumbnailTiles = 64;   // the Material panel's: the atlas's last tiles
inline constexpr u32  kLibraryThumbnailTiles = 64;    // Project materials' balls: its first tiles
inline constexpr u32  kSurfacePictureTiles = 4;       // the Surfaces' Moving and Standing still pictures, after those
inline constexpr u32  kHomeThumbnailTiles = 48;       // the pictures of maps and game levels, after the Surfaces'
bool                  upload_thumbnail(u32 tile, const std::vector<u8>& rgba128);
// app_main.cpp: the Content panel's preview store. Every prop's picture stays on the GPU at once, as
// BC1 tiles on 2 MB pages, so a scroll draws pictures without reading or uploading anything.
inline constexpr u32         kPreviewEdge = 128;
inline constexpr std::size_t kPreviewBytes = std::size_t{kPreviewEdge} * kPreviewEdge / 2;   // BC1: 8 B per 4x4 block
inline constexpr u32         kPreviewUploadBatch = 256;   // tiles per upload_previews call: 2 MB of staging
struct PreviewUpload {
    u32       slot{};
    const u8* bc1{};   // kPreviewBytes
};
struct PreviewTile {
    ImTextureID texture{};
    ImVec2      uv0, uv1;
};
bool        reserve_preview_slots(u32 count);   // pages for slots [0, count); false without a device or past 8192
bool        upload_previews(std::span<const PreviewUpload>);
PreviewTile preview_tile(u32 slot);   // no texture when the slot has no page
std::size_t preview_store_bytes();
std::filesystem::path shipped_data_dir();   // beside the executable: read-only data shipped with the editor
// Caches the editor rebuilds on demand: <app data>\cache, or %TEMP%\EchoConstruct\cache without LOCALAPPDATA.
// Never beside the executable, which may sit in a folder the user cannot write.
std::filesystem::path cache_dir();
std::filesystem::path app_exe_path();

// drag_bench.cpp: `echo_editor --bench drag`, B2 through the whole UI frame. `frame` runs one frame
// (false when the window is gone); `wait_gpu` blocks until that frame's pixels are done.
int run_drag_bench(Shell&, const std::function<bool()>& frame, const std::function<void()>& wait_gpu);
int run_stutter_bench(Shell&, const std::function<bool()>& frame, const std::function<void()>& wait_gpu);
// --selftest-drag-lights: drags light owners and other roots, then compares the frame with one drawn
// after a full light refresh, pixel for pixel (PNG bytes). Screenshots land in `shots`.
int run_drag_lights_selftest(Shell&, const std::function<bool()>& frame,
                             const std::function<Status(const std::filesystem::path&)>& screenshot,
                             const std::filesystem::path& shots);

}  // namespace echo::shell
