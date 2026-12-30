#pragma once
// The Inspector's rows that the Details panel shows too (inspector_panel.cpp). None of them opens a window or a section.
// `actor` is always the last picked object; edits reach every selected object the row is about, as one undo step.

#include <functional>
#include <optional>
#include <span>
#include <string_view>

#include <echo_contracts.hpp>
#include <echo/document-model/document.hpp>

namespace echo::shell {

struct Shell;

namespace inspector {

// First, each frame: reads the object again after an edit or when another one is picked.
void sync(Shell&, const model::Actor& actor);

// One component's card. `type` is its registry name without the Win10 suffix, "" when it has no editor of its own.
struct CardInfo {
    std::string_view type;
    CsNameHash       system{};
    int              order{};   // the editor's; 1000 without one
};
using CardFilter = std::function<bool(const CardInfo&)>;
bool has_cards(Shell&, const model::Actor&, bool locked, const CardFilter&);
void draw_cards(Shell&, const model::Actor&, bool locked, const CardFilter&, bool open_first);
void draw_card_rows(Shell&, const model::Actor&, bool locked, const CardFilter&);   // the same rows without the cards
void draw_card_messages();   // why the last add, remove or paste was refused

// The extra parts some objects have, by title: "Volume shape", "Blockout", "Launch tube", "Forward spawn", "Movement",
// "Detail levels", "What this object needs". Nothing is drawn for one the object does not have.
bool has_part(Shell&, const model::Actor&, bool locked, std::string_view title);
void draw_part(Shell&, const model::Actor&, bool locked, std::string_view title);

// Weight, friction and the like; collision setting, collision mesh and surface. `plain` leaves out what Details shows
// elsewhere and the rows in the engine's own words.
void draw_physics_body(Shell&, const model::Actor&, bool locked, bool plain);
void draw_collision_body(Shell&, const model::Actor&, bool locked, bool plain);

// What Behaviour's switches show. Empty: they differ, or none has it.
struct SolidState {
    std::size_t         objects{};   // how many of the selected have a collision shape these switches can change
    std::optional<bool> climb;
    std::span<const ActorId>                 ids;
    std::span<const codecs::CollisionPreset> stops;   // per id: BlockAll, TeamedPlayersOnly, DiscOnly, None, OverlapGrabbable or Custom
};
SolidState solid_state(Shell&, const model::Actor&);

void draw_add_component(Shell&, const model::Actor&, bool locked, const char* label);
void draw_cosmetic_display(Shell&, const model::Actor&);
bool has_cosmetic_display();
void draw_lighting_notes(Shell&, const model::Actor&, bool locked);
void draw_lights_on(Shell&, const model::Actor&);   // the lights this object carries
void draw_stored_values(Shell&, const model::Actor&, bool locked);   // every component, read as the file holds it
void draw_object_ref_row(Shell&, const model::Actor&, bool locked, u64 current_nodeid, const std::function<void(u64)>& chosen);

// The colours only this kind of object has: a team colour, a colour its script or its own copy sets.
bool has_own_colours();
void draw_own_colours(Shell&, const model::Actor&, bool locked);

// Selected things that are not objects. Each is a whole panel's body.
void draw_backdrop(Shell&);
void draw_object_piece(Shell&);
void draw_shape_group(Shell&);

}  // namespace inspector
}  // namespace echo::shell
