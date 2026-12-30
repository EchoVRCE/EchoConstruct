#pragma once

// Whether players can grab a level surface, push off it, or neither: read from the words of the solver body it
// ships in (physics_resource.hpp, the channel vocabulary). Bit19 makes the triangle visible to collision queries,
// the hand-grab ray among them, and the export keeps exactly those triangles in the CBVH. Bit12 and bit18 make it
// solid to the tracked player; the exclusion mask can still leave players out.
//
// Stock pairs every level word with a twin across bit19:
//   0x800EF0C4 solid, grabbable      <->  0x8006F0C4 solid, not grabbable ("Shield", mpl_combat_dyson and others)
//   0x800EE0C4 walk-through, grabbable <-> 0x8006E0C4 walk-through, not grabbable (mpl_arena_a)
// Make grabbable and Make not grabbable write the twin, keeping the type and exclusion masks.

#include <optional>
#include <span>
#include <string_view>
#include <vector>

#include <echo/codecs/collision_model.hpp>
#include <echo/codecs/physics_resource.hpp>
#include <echo_contracts.hpp>

namespace echo::codecs {

enum class GrabClass : u8 {
    Grabbable,     // hands hold it
    PushOnly,      // players stop against it and push off, but hands slide
    PassThrough,   // hands and players pass
    Mixed,         // an object whose triangles ship in bodies of different classes
};
std::string_view grab_class_name(GrabClass) noexcept;   // "grabbable", "push_only", "pass_through", "mixed"

bool players_collide(const BodyFilter&) noexcept;
GrabClass grab_class(const BodyFilter&) noexcept;

// The solver words the export writes for an actor's collision: its chosen preset, else Block All for collision
// generated from a model, else the stock bodies its triangles ship in. Empty when it writes no solver body.
std::vector<BodyFilter> exported_filters(const ActorCollision&);
// The class of what the export writes; nothing when the actor owns no collision.
std::optional<GrabClass> actor_grab_class(const ActorCollision&);

enum class GrabEditOutcome : u8 {
    Write,          // write `preset` (and for Custom, `filter`)
    Already,        // it is already as asked
    NoCollision,    // the actor owns no level collision
    MixedBodies,    // its stock triangles ship in bodies with different words: no single twin
    NoStockTwin,    // flipping bit19 gives a word no shipped level body carries
};
struct GrabEdit {
    GrabEditOutcome outcome{GrabEditOutcome::NoCollision};
    CollisionPreset preset{CollisionPreset::BlockAll};
    BodyFilter      filter;   // Custom's words
};
GrabEdit plan_grab_edit(const ActorCollision&, bool grabbable);

// Must-fail mutants for collision_ui_tests: Make not grabbable writes No collision instead of the twin, or a
// push-off-only word reads as pass-through.
enum class GrabFault : u8 { None, OffWritesNone, PushReadsPass };
void set_grab_fault(GrabFault) noexcept;

}  // namespace echo::codecs
