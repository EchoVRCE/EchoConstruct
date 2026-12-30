#pragma once
// What makes a sliding object open: somebody near it, the start of the round, or events other objects send. Read back
// from the object's own script, so there is no second record to go stale.
#include <echo/foundation/primitives.hpp>
#include <echo/persistence/project.hpp>
#include <echo/scripting/event_registry.hpp>
#include <echo/scripting/graph_starters.hpp>
#include <ui/inspect.hpp>

#include <optional>
#include <span>
#include <string>
#include <vector>

namespace echo::ui {
class EditorController;

enum class DoorOpens : u8 { Near, RoundStart, ByObject };

struct DoorOpening {
    DoorOpens opens = DoorOpens::Near;
    f32       distance = 4.f;      // Near: from the door's middle to each side of its zone
    f32       stays_open = 3.f;    // Near: after the last player left. ByObject: 0 waits for close_on
    f32       wait = 10.f;         // RoundStart
    u64       open_on = 0, close_on = 0;   // ByObject
    std::optional<ActorId> zone;   // Near: empty when it was deleted
};

// nullopt: nothing moves the object, or a script this can't read back does.
std::optional<DoorOpening> door_opening(const EditorController&, ActorId door);

// Replaces the object's script, one undo step. Near makes a trigger zone around the door or keeps the one it has.
// Refuses an object that doesn't slide or turn yet, and one whose script does more than move it.
Status set_door_opening(EditorController&, const script::EventRegistry&, ActorId door, const DoorOpening&, std::string label);
// The same as part of the caller's undo step.
Status write_door_opening(EditorController&, const script::EventRegistry&, ActorId door, const DoorOpening&, const std::string& label);

// The zone that opens the door; empty for any other object.
std::optional<ActorId> door_zone(const EditorController&, ActorId door);
// The same, when the zone does nothing else: it goes when the door goes. `going`: the objects deleted with the door.
std::optional<ActorId> zone_only_for(const EditorController&, ActorId door, std::span<const ActorId> going = {});
// A moved door takes its zone along, in the same undo step.
void door_zones_follow(const EditorController&, std::span<const inspect::ActorMove>, std::vector<persist::AuthoredCommand>& extra);

// The starter that counts who is near, and what it needs to know.
inline constexpr const char* kNearDoor = "door_near";
Result<std::vector<script::StarterArg>> near_door_args(const EditorController&, u64 enter, u64 exit, f32 stays_open, f32 slide_time);
// What `node` hears in a script made from that starter; None for any other script or step.
enum class NearStep : u8 { None, Comes, Goes };
NearStep near_step(const script::AuthoredGraph&, u32 node);

// The picked objects and, for each sliding door among them, the frame it stands in: it is copied and cut with its door.
std::vector<ActorId> with_door_frames(const EditorController&, std::span<const ActorId> picked);

// For copied doors, part of the caller's undo step: a zone and a flag of its own, so the copy opens by itself.
Status separate_copied_door(EditorController&, ActorId copy, std::span<const ActorId> copies, const std::string& label);

}  // namespace echo::ui
