#pragma once
#include <optional>

#include <echo/foundation/primitives.hpp>

namespace echo::shell {

struct Shell;
struct AddPlace;            // add_catalog.hpp; not included, so the agent's ops (built without the icon font) can include this
enum class AddItem : u8;

struct PlacementVary {                 // per project view state, saved beside the snap settings; never in the document
    bool  random_turn = false;  float turn_step_deg = 15.f;   // 0 = any angle
    bool  random_size = false;  float size_min = 0.9f, size_max = 1.1f;
    bool  align_to_surface = false;                           // up axis follows the surface normal
};
PlacementVary& placement_vary(Shell&);

struct PlacementVariation { float yaw_deg = 0.f; float scale = 1.f; std::optional<Vec3> up; };
// Pure apart from the RNG: what the next placement at `place` gets. Called once per placed object BEFORE its
// create, so the variation is part of the one create step (no second undo entry).
PlacementVariation next_variation(Shell&, const AddPlace& place);
bool vertex_snap_held(const Shell&);    // V held during a gizmo drag (read by the gizmo; no global key)
void open_placement_options(Shell&);    // popover: the PlacementVary rows; W4-MENUS calls it
const char* placement_options_unavailable_reason(const Shell&);   // nullptr = available

// next_variation above is a Content prop's; this one is the row's, so a gameplay object never varies.
PlacementVariation next_variation(Shell&, const AddPlace& place, AddItem);
u64                placement_vary_seed();    // this session's, as the Info logs it
// What placement_vary returns. Inline, so the agent's snap.options (linked without the app) holds the same one.
inline PlacementVary& placement_vary_state() {
    static PlacementVary vary;
    return vary;
}
void               draw_placement_options(Shell&);   // the gizmo pass draws it every frame; it shows once opened

}  // namespace echo::shell
