#pragma once

// G1: the gameplay pieces of a level as typed objects over X3's decoded tables. Spawns, goals and
// discs stay ordinary actors (they move with the gizmo and undo like any edit); this facade reads
// them back, allocates spawn ids and prepares the components a new spawn is placed with.

#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

#include <echo_contracts.hpp>

namespace echo::model::gameplay {

// The spawn-id law (BUILD_AND_PLAY.md s4): id = slot + 100 * team, slot < 16.
enum class Team : u8 { Blue, Orange, Spectator, Social, Other };
inline constexpr u32 kTeamStride = 100;
inline constexpr u32 kSlotsPerTeam = 16;
inline constexpr u32 kUnsetId = 0xFFFF;   // arena_a's Primary carries it
inline constexpr u32 kPrimaryFlag = 0x10;  // SR15SpawnPointCD component_flags "Primary"

// The one Primary definition (G1 and V1): the flag, or the unset id arena_a's Primary carries.
constexpr bool is_primary_spawn(u32 id, u32 component_flags) noexcept {
    return (component_flags & kPrimaryFlag) != 0 || id == kUnsetId;
}

std::string_view team_name(Team) noexcept;   // "Blue", "Orange", "Spectator", "Social", "Other"
u32              spawn_id(Team, u32 slot) noexcept;

enum class SpawnKind : u8 {
    Team,        // id = slot + 100 * team
    Primary,     // the fallback every player reaches when their id is missing
    Protected,   // 10000 / 10100 on arena_a: meaning undecoded, never renumbered (A16)
    Other,       // any other stock series (400 in the lobbies)
};

struct Spawn {
    ActorId   actor{};
    u32       id{};
    Team      team{Team::Other};
    u32       slot{};
    SpawnKind kind{SpawnKind::Other};
};

struct Goal {
    ActorId             actor{};
    std::optional<Team> team;   // unset on one lobby_b_arena goal
    // `goalbox` as stored: baked at the goal's import (or copied-from) pose. The export carries it,
    // and the goal's other volumes, to wherever the actor now stands (PlacementPoses).
    Obb box;
};

struct Disc {
    ActorId actor{};
};

enum class Mode : u8 { Arena, Combat, Social };

struct Gameplay {
    std::vector<Spawn> spawns;
    std::vector<Goal>  goals;
    std::vector<Disc>  discs;
    std::size_t        trigger_bindings{};   // CR15TriggerCR: the grenade remote, not a mode signal (FROMSCRATCH_PLAN §10.5)

    std::size_t count(Team) const noexcept;   // team-slot spawns only
    std::size_t count(SpawnKind) const noexcept;
    // What the content says the map is: goals make an arena, a trigger binding a combat map.
};

// The Hierarchy's name for a spawn. On a combat map the 200 series is the shared pool both teams
// spawn from, not spectators.
std::string spawn_label(const Spawn&, Mode);

Gameplay read_gameplay(const Document&);

// The lowest slot of `team` whose id no spawn uses; nullopt when all 16 are taken or the team has
// no id series (Other).
std::optional<u32> next_free_slot(const Gameplay&, Team);

// A new spawn is a copy of an existing one (same team when there is one), renumbered.
struct SpawnPlan {
    ActorId prototype{};
    Team    team{};
    u32     slot{};
    u32     id{};
};
Result<SpawnPlan> plan_spawn(const Document&, Team);
// The same plan with its prototype taken from `prototypes` (another level the caller borrows a spawn from);
// the slot and id are still the next free ones of the first document.
Result<SpawnPlan> plan_spawn(const Document&, Team, const Document& prototypes);

// Rewrites a copied spawn actor's components for `id`: sets the id and clears the Primary flag, so
// a copy of the Primary never makes a second one. Refuses components without a spawn table.
Status stamp_spawn(std::vector<ComponentInstance>& components, u32 id);

// Every spawn id the level uses.
std::unordered_set<u32> spawn_ids(const Document&);

// A pasted, duplicated or added copy of a spawn takes the next id of its team no spawn in `used`
// holds, and `used` then holds it, so the copies of one gesture never share an id. A copy of the
// Primary becomes a Blue spawn, as Add Spawn Point's does, unless the level has no primary left. Components without a spawn, a spawn of
// no team series, or a team with every slot taken are left as they are (V1 reports a duplicate id).
void renumber_copied_spawn(std::vector<ComponentInstance>& components, std::unordered_set<u32>& used);

// Per-level plumbing the engine needs besides the gameplay pieces (BUILD_AND_PLAY.md s4). What
// the Document models; CGameLevelInfo and the net declarations travel as carried files.
struct Plumbing {
    std::size_t spectator_cameras{};   // CR15NetSpectatorCameraCR
};
Plumbing read_plumbing(const Document&);

// G3: a game-mode preset is the -gametype Play launches with, the gametype the map file lists
// first, and the parent level a new map of that mode starts under.
struct Preset {
    Mode             mode{};
    std::string_view key;        // "arena": what a project stores
    std::string_view label;      // "Arena"
    std::string_view gametype;   // "echo_arena"
    std::string_view parent;     // "r14_glb_global_mp"
    std::string_view summary;    // one line for the panel
};
std::span<const Preset> presets() noexcept;
const Preset&           preset_of(Mode) noexcept;
std::optional<Mode>     mode_from_key(std::string_view) noexcept;

// What the mode needs of the map, in one plain sentence each; empty when nothing is missing.
// The per-team minimums are V1's validation rules; these are the pieces the mode cannot load without.
std::vector<std::string> missing_for(Mode, const Gameplay&);

}  // namespace echo::model::gameplay
