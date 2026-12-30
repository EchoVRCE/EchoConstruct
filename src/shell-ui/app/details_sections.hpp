#pragma once
// The pieces of the Details panel. details_part.cpp draws the name line, the section headers and the order; each function
// below draws one section's body, for everything selected at once, and its own edits are one undo step each.

#include <span>
#include <string>

#include <echo_contracts.hpp>

namespace echo::shell {

struct Shell;

// What Details is showing. The spans stay valid for the frame.
struct DetailsTarget {
    std::span<const ActorId> actors;   // the last picked one first
    std::span<const LightId> lights;   // the last picked one first
    bool                     locked{};   // some of it is locked: show the values, change nothing
};

// ---- details_light.cpp. Called only when the selection is lights and nothing else.

void        draw_details_light(Shell&, const DetailsTarget&);            // colour, brightness, reach, kind, cone, shadows, what it lights up
void        draw_details_light_advanced(Shell&, const DetailsTarget&);
std::string details_light_summary(Shell&, const DetailsTarget&);         // the closed header: "Spot, 12 m". Asked every frame

// ---- details_look.cpp. `actors` holds objects only; draw_material_look (ux6_parts.hpp) is the same body for one material.

bool        details_have_look(Shell&, const DetailsTarget&);             // every object has a material to change. Asked every frame
void        draw_details_look(Shell&, const DetailsTarget&);             // colour, shine, material
std::string details_look_summary(Shell&, const DetailsTarget&);          // "Painted steel", "Mixed". Asked every frame

// ---- effect_editor.cpp

void        draw_effect_copy(Shell&, ActorId);                           // pictures, movement and values of the user's version of the effect it plays

// ---- details_faces.cpp

void        cut_faces(Shell&);                                           // take_details() with the cut faces job
const char* cut_faces_unavailable(const Shell&);                         // why not, in user words; "" when it can start

}  // namespace echo::shell
