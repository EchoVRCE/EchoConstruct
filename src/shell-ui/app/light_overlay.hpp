#pragma once
// BAKE_LIGHTS_AUTHORING §7.4 (packet LV): light icons, selection wires and labels over the viewport image, and
// the click that selects a light. Until UI_GIZMOS's GizmoOverlay lands, this is the only thing that draws lights.
#include <optional>
#include <utility>
#include <vector>
#include <span>
#include <utility>

#include <imgui.h>

#include <echo_contracts.hpp>

namespace echo::shell {

struct Shell;

// Every light's icon at a constant screen size, the selected lights' range, cone or arrow, and a label on the
// hovered and selected lights. Draws nothing in the game view or with the markers layer off.
// The new layout shows the selected lights and the ones the user added, unless View options > All icons is on.
void draw_light_icons(Shell&, ImVec2 image_origin, ImVec2 image_size);
inline constexpr f32 kLightIconRange = 20.f;   // metres; in the new layout an unselected light farther off has no icon
// A document was opened: its lights are the game's own unless it came from a project.
void note_stock_lights(Shell&);
// A left click on the viewport: selects the light under the cursor (cycling through a stack on repeated clicks)
// and returns true, or returns false when no light icon is there, so the caller picks meshes instead.
bool pick_light_icon(Shell&, ImVec2 image_origin);
// True when a light icon lies under the cursor; selects nothing.
bool light_icon_under(ImVec2 image_origin);
// Every light icon drawn this frame: its light and its centre in image pixels.
std::vector<std::pair<LightId, ImVec2>> drawn_light_icons();
// Where a duplicate of `lights` lands from its source, in world metres: along the view's right axis, far enough
// that the copy's icon clears its source's at the deepest source, and never under half a metre.
Vec3 light_duplicate_aside(Shell&, std::span<const LightId> lights);

// Where the light controls were drawn last frame (window pixels), for --selftest-lights's real clicks and drags.
struct LightClickTargets {
    std::optional<ImVec2> add_point, add_spot;            // the Content panel's Lights row
    std::optional<ImVec2> brightness_min, brightness_max;  // the Inspector's Brightness slider
    std::optional<ImVec2> menu_add_light, menu_add_point;  // the "Add Light" menu and its Point light item
};
LightClickTargets& light_click_targets();

// The level's own reflection probes: icons with the markers layer on, the click and drag box that select one,
// its inspector card and Delete. While the move handles drag a probe its icon draws at `preview`.
void                draw_probe_icons(Shell&, ImVec2 image_origin, ImVec2 image_size);
bool                pick_probe_icon(Shell&, ImVec2 image_origin);
bool                probe_icon_under(ImVec2 image_origin);   // selects nothing
std::vector<u32>    probes_in_drag_box(ImVec2 lo, ImVec2 hi);   // image pixels, over the icons drawn last
std::optional<u32>  selected_probe(Shell&);
// Scene's rows for them, those `search` fits; false when there are none.
bool                draw_probes_group(Shell&, float row_height, std::string_view search);
void                preview_probe(std::optional<std::pair<u32, Vec3>> preview);
void                draw_probe_card(Shell&);
void                delete_selected_probe(Shell&);

}  // namespace echo::shell
