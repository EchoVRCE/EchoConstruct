#pragma once
// F3 in the viewport: the Collision overlay, slab clicks and handles, the Collision Slab card and the Add Smoothing
// Collision menu. The logic lives in ui/collision_overlay.hpp; this file projects, draws and wires ImGui.
#include <optional>
#include <utility>

#include <imgui.h>

#include <echo_contracts.hpp>

namespace echo::shell {

struct Shell;

std::optional<u64> selected_collision(const Shell&);
void draw_collision_overlay(Shell&, ImVec2 image_origin, ImVec2 image_size);
// Scene's rows for the invisible blocks and walls the user placed, those `search` fits; false when there are none.
bool draw_invisible_shapes_group(Shell&, float row_height, std::string_view search);
bool pick_collision_slab(Shell&, ImVec2 image_origin);              // true when the click selected collision
bool select_collision_in_box(Shell&, ImVec2 lo, ImVec2 hi);         // image-relative; true when a slab was taken
bool collision_handle_hovered();
// Screen pixels from the selected shape's centre to its nearest face handle, ignoring any on the centre; nullopt with none.
std::optional<float> collision_face_handle_clearance(Shell&, ImVec2 image_origin, ImVec2 image_size);
float gizmo_centre_zone();   // screen pixels round the gizmo's centre where its centre and plane handles sit
// The selected shape's key and its box as drawn (a drag in progress shows where it is going); nullopt with none.
std::optional<std::pair<u64, Obb>> selected_collision_box(Shell&);
// The W/E/R gizmo's drag: drawn by the handles and the card in place of the stored box until it is cleared.
void preview_collision_box(std::optional<Obb>);
// A committed gizmo box, shown until the overlay's rebuild (on a worker) carries it, so the box does not jump back.
void hold_collision_box(u64 key, const Obb&);
bool run_collision_handles(Shell&, ImVec2 image_origin, ImVec2 image_size, bool inside, bool pressed);
void draw_collision_card(Shell&);
void delete_selected_collision(Shell&);
void draw_add_smoothing_menu(Shell&);
bool add_smoothing_shape(Shell&, bool panel, std::optional<Vec3> at);   // Add › Collision: a box, or a panel
void draw_collision_view_item(Shell&);
void set_collision_view(bool on);   // what F3 and the View menu toggle
void set_grab_view(bool on);        // View > Grabbable surfaces
bool collision_view_shown();
bool grab_view_shown();
struct GrabViewItemProbe {
    float x{}, y{};
    int   frame{-1};   // ImGui frame it was last drawn on: the View menu was open
};
void collision_toolbar_button(Shell&);

}  // namespace echo::shell
