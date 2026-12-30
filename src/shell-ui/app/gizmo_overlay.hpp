#pragma once
// UI_GIZMOS G1 (§5.3-§5.8): the gizmo icons over the viewport image in place of the marker cubes. Tiers, pips,
// badges for the clustered pile, the pick list, click-cycling, labels, View > Gizmos and its settings. Ownerless
// lights stay with the light tool (light_overlay.cpp), which draws and selects them.
#include <array>
#include <functional>
#include <iosfwd>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <echo/document-model/scene_delta.hpp>
#include <imgui.h>

#include <ui/gizmo_model.hpp>
#include <ui/gizmo_wires.hpp>
#include <echo/renderer/canvas_raster.hpp>
#include <ui/canvas_layouts.hpp>
#include <ui/screen_catalog.hpp>

#include "shell.hpp"

namespace echo::render {
class PreviewRenderer;
}

namespace echo::ui::screen_edits {
struct OwnImage;
}

namespace echo::shell {

// Every frame the viewport draws, after the light icons: icons, badges, pips, hover tooltip and labels.
void draw_gizmo_icons(Shell&, ImVec2 image_origin, ImVec2 image_size);
// The handles the last handle frame recorded, and the pick-mode link line to the mouse.
void draw_handles(Shell&, ImVec2 image_origin, ImVec2 image_size);
// A left click on the viewport. An icon selects its actor, a badge opens the pick list (a second click on it
// frames its members), a repeated click on the same spot cycles through the marks under it. False when no
// mark is under the cursor, so the caller picks lights and meshes instead.
bool pick_gizmo_icon(Shell&, ImVec2 image_origin);
// True when an unblocked icon or badge lies under the cursor; selects nothing.
bool gizmo_icon_under(const Shell&, ImVec2 image_origin);
// The 3D pick passes through a stock marker whose icon is faded out or whose category is off (§5.7).
bool gizmo_pick_skipped(ActorId);
// Actors whose drawn part icon (an effect or billboard on a mesh actor) lies in the box, image pixels; unblocked only.
std::vector<ActorId> gizmo_part_actors_in_box(const Shell&, ImVec2 lo, ImVec2 hi);
// Lights whose drawn icon lies in the box, image pixels: the overlay draws an owned light's icon, which the light
// overlay may have culled or never drawn.
std::vector<LightId> gizmo_lights_in_box(const Shell&, ImVec2 lo, ImVec2 hi);
// The pick list popup, inside the viewport window after its input catcher.
void draw_gizmo_popups(Shell&);
// The model the icons were drawn from; null before a level opens.
const ui::GizmoModel* gizmo_model();

void draw_gizmo_menu(Shell&);   // View > Gizmos
// Where Gizmos > Add visibility zone puts a new zone: around the selected objects, else in front of the camera.
Obb new_vis_zone_box(Shell&);
bool read_gizmo_setting(Settings&, std::string_view key, std::string_view value);
void write_gizmo_settings(const Settings&, std::ostream&);
bool game_ui_on(const Shell&);   // the Game UI canvases setting, unless ECHO_NO_GAME_UI=1 forces it off
void set_all_icons(Shell&, bool on);   // View options > Icons and Zones, in the new layout
void set_all_zones(Shell&, bool on);
void set_gizmo_categories(Shell&, u32 categories);
void set_gizmo_labels(Shell&, GizmoLabels);
void set_gizmo_scale(Shell&, f32 icon_size, f32 distance);
void set_game_ui(Shell&, bool on);

struct GizmoFrameStats {
    u32 items{};       // model items
    u32 survivors{};   // past filter, cull and fade
    u32 marks{};       // drawn singletons and badges
    u32 badges{};
    u32 labels{};
    f32 cpu_ms{};      // the whole overlay this frame: layout, draw lists, labels
};
const GizmoFrameStats& gizmo_frame_stats();
// A world point in window pixels through `view_proj`, for an image at `origin` of `image` pixels; none behind the eye.
std::optional<ImVec2> to_screen(const render::Mat4& view_proj, const Vec3& p, ImVec2 origin, ImVec2 image);

// §3.3 shell stubs: G1 creates them empty, the named packet fills the bodies.
struct GizmoOverlayFrame { std::span<const ui::GizmoItem> items; std::span<f32> alpha; std::span<const Vec3> points;
                           u64 serial; const ui::GizmoModel* model; ui::GizmoWireState wires;
                           std::span<const u32> to_probe = {}; };   // the items whose points request_icon_occlusion sends
void publish_gizmo_wires(const GizmoOverlayFrame&, render::PreviewRenderer&);      // gizmo_overlay_wires.cpp (G3)
void refresh_gizmo_wire_sources(const model::Document&);                           // G3: after each model rebuild
void clear_gizmo_wires(render::PreviewRenderer&);                                   // G3: no level open
void request_icon_occlusion(GizmoOverlayFrame&, render::PreviewRenderer&);         // gizmo_overlay_occlusion.cpp (G5)
void apply_icon_occlusion(GizmoOverlayFrame&, const render::PreviewRenderer&);
// Per item, 1 where the newest answer found something in front of it. Empty while the probe is off.
std::span<const u8> icons_behind(const ui::GizmoModel&, const render::PreviewRenderer&);
// New layout: a light with something in front of it, by the last frame draw_gizmo_icons drew.
bool light_behind(LightId);
struct IconOcclusionStats {
    u64 requested_serial{}, answered_serial{};
    u32 points{};     // icon points sent with the newest request
    u32 occluded{};   // points behind the scene in the newest answer
    u32 dimmed{};     // items dimmed this frame
};
void wire_canvases(Shell&);                                                         // canvas_wiring.cpp (U4)
void note_canvas_deltas(std::span<const model::SceneDelta>);
bool refresh_canvases(Shell&);   // re-wires after canvas-relevant deltas; true while the viewport must keep drawing
void draw_canvas_inspector(Shell&, ActorId);
bool screen_lacks_pictures(Shell&, ActorId);   // canvas_wiring.cpp: a picture it names is not in the user's copy of the game
// canvas_wiring.cpp (SCREENUI P2): the raster's preview slots and bound RTs as ImGui images, and a screen's pages.
// A no-op while nothing changed. Returns the layout the slot now holds: a new one after every edit of `canvas`.
const void*          show_canvas_preview(Shell&, render::PreviewSlot, u64 canvas, const ui::ScreenStart& = {});
// What the preview of `canvas` leaves out; null while it can't be read.
std::shared_ptr<const ui::CanvasParts> canvas_parts(Shell&, u64 canvas, const ui::ScreenStart& = {});
// What an actor's scripts set on this canvas row of it when the level starts, as the map shows it.
ui::ScreenStart      screen_start_of(Shell&, ActorId, u32 actor_row);
// "A script writes this text when the level starts." with a link to the script; nothing when none writes it.
void                 draw_script_writes(Shell&, ActorId, u32 actor_row, u64 element, bool picture);
void                 clear_canvas_previews(Shell&);
render::CanvasStatus canvas_preview_status(Shell&, render::PreviewSlot);
ImTextureID          canvas_preview_texture(Shell&, render::PreviewSlot);   // 0 while the slot holds no image
ImTextureID          canvas_thumbnail(Shell&, u64 canvas);                  // a bound canvas's RT; 0 when unbound
bool                 canvas_wiring_busy(Shell&);   // a rewire or raster work waits for the renderer's next frame
struct ScreenPageRef {
    ActorId     actor;
    u32         row{};      // CanvasRowSet row
    u64         canvas{};   // its uiasset
    std::string label;
    bool        opens_first{};   // the page the game starts on, as far as the level says
};
// Every page of the screen `actor`'s page `row` belongs to, in page order; empty for a single screen.
std::vector<ScreenPageRef> screen_pages(Shell&, ActorId actor, u32 row);
// Shows that page in the viewport, in place of the one its screen showed; a no-op for a single screen.
void show_screen_page(ActorId actor, u32 row);
// A screen or kiosk with alternate pages. Showing another page is editor view state: the level keeps `stock_row`.
struct KioskPages {
    std::vector<ScreenPageRef> pages;
    u32                        shown_row{};   // the page the viewport draws
    u32                        stock_row{};   // the page the level shows first
    bool                       in_viewport{true};   // false: the game adds this kiosk's screen at runtime
};
std::vector<KioskPages> level_kiosks(Shell&);
// What a screen is called: its actor's name, else its canvas's; an edited copy keeps the name of the canvas it copies.
std::string screen_name(Shell&, std::optional<ActorId>, u64 canvas);

// Editing a screen from a click in the level (canvas_wiring.cpp). screen_target names the screen whose image the clicked
// actor shows; screen_parts lists what can be changed on it; the setters are one undo step each.
struct ScreenTarget {
    ActorId     actor;          // the actor carrying the screen: the source's when the clicked one shows a shared copy
    u32         row{};          // CanvasRowSet row, for screens_page_open
    u32         actor_row{};    // the row among its actor's canvas rows, for the edits
    u64         canvas{};
    std::string name;
    bool        shared{};       // the clicked actor shows another actor's screen
    bool        editable{};
};
struct ScreenPart {
    u64                               element{};
    std::string                       name;
    std::optional<std::string>        text;
    u32                               text_room{};   // the most characters `text` may have
    std::optional<std::array<f32, 4>> colour;        // RGBA, 0..1
    bool                              image{};       // its picture can be replaced
    bool                              hidden{};
};
std::optional<ScreenTarget> screen_target(Shell&, ActorId clicked);
std::vector<ScreenPart>     screen_parts(Shell&, const ScreenTarget&);
Status                      set_screen_text(Shell&, const ScreenTarget&, u64 element, std::string_view text);
Status                      set_screen_colour(Shell&, const ScreenTarget&, u64 element, const std::array<f32, 4>& rgba);
// `image` from ui::screen_edits::encode_own_image, which is slow: run it off the UI thread.
Status                      set_screen_image(Shell&, const ScreenTarget&, u64 element, ui::screen_edits::OwnImage image);

// app_main.cpp: an ImGui image of `source`'s resource, which is asked for after this frame's render. At most 8 a frame.
ImTextureID canvas_texture(std::function<ID3D12Resource*()> source);
const ui::ScreenCatalog& screen_catalog();   // canvas_wiring.cpp (SCREENUI P1): rebuilt with the bound set
// The `nth` bound draw that shows `texture`'s screen on a stand-in strip; none until canvases bind.
const render::CanvasDraw* stand_in_screen(u64 texture, std::size_t nth);
// The nearest Free World canvas quad the last frame drew under the ray; distance in units of |ray.dir|.
struct WorldCanvasHit { ActorId actor; f32 distance; };
std::optional<WorldCanvasHit> pick_world_canvas(Shell&, const render::Ray&);
std::optional<Aabb> screen_bounds(Shell&, std::span<const ActorId>);   // around the quads the last frame drew for them
// From the object's origin to the middle of its screen, in metres along its own axes. Only for an object that shows
// nothing but screens. Right after an edit it is the last one known, so handles that stand there don't jump.
std::optional<Vec3> screen_middle(Shell&, ActorId);
// A line around the in-world screens of the picked objects. The renderer outlines only what has a model.
void                draw_screen_outlines(Shell&, ImVec2 origin, ImVec2 image);
std::optional<Vec3> screen_size(Shell&, ActorId);                      // width, height and depth of its first screen's quads
bool                only_marker(const Shell&, ActorId);                // nothing of it is drawn but the marker cube
// What a click at a viewport pixel means. A Free World canvas has no placement.
struct ClickHit { render::PickHit at; bool on_screen; };
std::optional<ClickHit> click_hit(Shell&, f32 x, f32 y);

}  // namespace echo::shell
