#pragma once

// Which actors the game mode depends on, read from the decoded gameplay tables (X3).
//
// Delete uses `is_gameplay_host` to refuse removing a `required` host, and `gameplay_references`
// to see which actors a gameplay table names by nodeid (a flag's home base, a trigger's actors).

#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <echo_contracts.hpp>

namespace echo::model {

enum class GameplayRole : u8 {
    NamedObjective,   // blue_goal / orange_goal / game_frisbee: the arena wiring looks these up by name
    Goal,             // CR15FlagBaseCR
    Disc,             // CR15FrisbeeCR, or CR15FlagCR: all 8 stock flag rows sit on a disc actor
    InputTrigger,     // CR15TriggerCR, the grenade remote
    SpawnPoint,       // CR15SpawnPointCR
};

struct GameplayHost {
    GameplayRole role{};
    bool         required{};   // removing it breaks the game mode's load or wiring
    std::string  reason;       // plain language, names the team or spawn id where there is one
};

// The most binding role the actor plays, or nullopt for an ordinary actor. Only the actor itself
// is inspected: a caller deleting a subtree asks once per actor in it.
std::optional<GameplayHost> is_gameplay_host(const Actor& actor);

// The game-mode part an actor is that a level holds one of per identity: a team's goal
// (CR15FlagBaseCR teamid, A15) or the disc. Placement points a reference to such an actor in another
// level at the destination's actor with the same identity. nullopt for anything else.
std::optional<std::string> gameplay_identity(const Actor& actor);

struct GameplayReference {
    ActorNameHash    from{};     // the actor hosting the gameplay component
    CsNameHash       system{};
    std::string_view field;      // e.g. "homebaseactor.nodeid"
    ActorNameHash    to{};       // the actor it names
};

// Every set actor reference in the level's gameplay tables, in actor order. The unset symbol and
// zero are "no actor" and are skipped.
std::vector<GameplayReference> gameplay_references(const Document& doc);
// One actor's references, appended to `out`, in the order the document overload lists them.
void gameplay_references(const Actor&, std::vector<GameplayReference>& out);
// Whether `value` (an element of `comp.fields`) is one of the typed actor-reference fields above.
bool is_actor_reference_field(const ComponentInstance& comp, const FieldValue& value);

}  // namespace echo::model
