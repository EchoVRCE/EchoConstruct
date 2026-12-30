#pragma once
// What happens when a player enters or leaves a trigger zone. The choices are read back from the map's own scripts, so
// there is no second record to go stale. Every change is one undo step. No toolkit: tools drive this without a window.
#include <optional>
#include <span>
#include <string>
#include <vector>

#include <echo/document-model/document.hpp>
#include <echo/foundation/primitives.hpp>
#include <echo/scripting/screen_nodes.hpp>

namespace echo::ui {
class EditorController;
struct PreflightFinding;
}

namespace echo::ui::zones {

enum class When : u8 { Enter, Leave };
enum class Does : u8 { Show, Hide, OpenDoor, PlaySound, Message, Point, Teleport, OwnScript };

struct Action {
    Does                  does{};
    std::optional<ActorId> object;   // Show, Hide, OpenDoor, and the screen of a Message; empty when it was deleted
    u32                   sound{};
    std::string           text;
    script::ScreenKey     component, element;   // the Message's text on its screen
    bool                  orange{};
    Vec3                  to{};
};

// One choice as the map holds it: `node` is the step of `graph` that hears the zone.
struct Wired {
    Action      action;
    std::string graph;
    u32         node{};
};

bool             is_trigger_zone(const model::Actor&);
std::vector<u64> zone_events(const model::Actor&);   // those set for entering and leaving; empty for any other object

// New events of the zone's own for entering and leaving. What waited for the old ones no longer hears it.
Status give_fresh_events(EditorController&, ActorId zone, const std::string& label);

std::vector<Wired> wired_actions(const EditorController&, ActorId zone, When);

// Why `object` can't be shown, hidden or opened as a door; ok when it can.
Status object_refusal(const EditorController&, ActorId object, Does);

// `door_lift` is how far a door slides up. OwnScript makes a script that starts with the zone. Answers the script's name.
Result<std::string> add_action(EditorController&, ActorId zone, When, const Action&, f32 door_lift = 3.f);
Status              remove_action(EditorController&, ActorId zone, When, const Wired&);
Result<std::string> change_action(EditorController&, ActorId zone, When, const Wired&, const Action& next, f32 door_lift = 3.f);

// For deleting `zones`: takes away what they did, all but the user's own scripts. A copy that stays keeps its choices.
// Part of the caller's undo step.
Status forget_zones(EditorController&, std::span<const ActorId> zones);

// The problems of a zone's script about a deleted object, one line for each step, told as one problem of the zone.
void tell_lost_objects(const EditorController&, std::vector<PreflightFinding>&);

}  // namespace echo::ui::zones
