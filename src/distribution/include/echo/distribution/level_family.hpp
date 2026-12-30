#pragma once

// A level's family (WEEK_PLAN_1016 D1). Two relations a level has, never one another's stand-in:
//   parent  the gamespace it nests in (CGameLevelResource+0x10): mpl_lobby_b_arena's is r14_glb_global_mp.
//   host    the level whose runtime load brings it in additively: mpl_lobby_b2 hosts mpl_lobby_b_arena.
// Stock levels come from registry/level_session_roles.tsv (parent_hash, host_hash); a project's own levels
// come from the overlay the project sets, consulted first. The composite view, bakes and Play read both.

#include <filesystem>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

#include <echo/foundation/primitives.hpp>

namespace echo::dist {

struct LevelFamily {
    u64                self{};
    std::vector<u64>   parent_chain;   // nearest parent first, ending at the root; empty for the root
    std::optional<u64> host;
    std::vector<u64>   siblings;       // the other levels with the same host, ascending
    std::vector<u64>   children;       // the levels this one hosts, ascending
};

// A project level's family, stored in the project and recorded when the level is created: a level
// made from a template records the template's parent (and host, if it has one).
struct ProjectLevelFamily {
    u64                self{};
    u64                parent{};
    std::optional<u64> host;
};

namespace family_codes {
inline constexpr std::string_view kTable   = "LEVEL.FAMILY.TABLE";     // level_session_roles.tsv is missing or damaged
inline constexpr std::string_view kUnknown = "LEVEL.FAMILY.UNKNOWN";   // neither a roster level nor a project level with a family
inline constexpr std::string_view kBroken  = "LEVEL.FAMILY.BROKEN";    // a project family names a missing parent or host, or loops
}

// Reads <registry_dir>/level_session_roles.tsv in place of the current table. A damaged row, or a
// parent or host that is not a level of the table, refuses the whole table, naming the row; the
// refused table stays the answer to every query until a load succeeds. Without a call the first
// query reads the table from registry_dir().
Status load_level_families(const std::filesystem::path& registry_dir);

// Replaces the project overlay. An entry shadows a roster row of the same hash.
void set_project_families(std::span<const ProjectLevelFamily> families);

// Refuses a level in neither the overlay nor the roster; a project level is never taken for a root.
Result<LevelFamily> level_family(u64 level_hash);

// The chain above stock level `level_hash` as the roster records it, nearest first (empty for a root), ignoring the
// project overlay, which may re-parent the very level a project copies. nullopt when the roster lacks the level.
std::optional<std::vector<u64>> stock_parent_chain(u64 level_hash);

// The stock sub-levels stock level `level_hash`'s own scripts stream, ascending, from
// <registry_dir>/level_script_streams.tsv (tools/level_script_streams.py): gauss's celebration rooms, which
// r14_glb_global_mp loads when gauss's level script asks. Empty for a level the table does not list, or when the
// registry has no such table. A damaged row refuses the roles table with it.
std::vector<u64> stock_script_streams(u64 level_hash);

// What Play launches to test a level: its host if it has one, else the level itself; nullopt when
// level_family refuses it.
std::optional<u64> play_level_for(u64 level_hash);

// r14_glb_global_tutorial, the gamespace of the single-player tutorial sections (mpl_tutorial_hands,
// _air_brake, _boost, _movement, _master). Only the game's own tutorial flow loads it, in place of
// r14_glb_global_mp; every multiplayer session, Play's -level launch included, runs under global_mp. A level
// under it pulls it in beside global_mp, and the second CR15NetMetricsCS fails its init: the level never
// finishes loading and the game's watchdog ends it ("Deadlock detected!").
inline constexpr u64 kTutorialGlobal = 0xE24C89DF8235DD7AULL;

// Whether a level whose parent is `parent` loads under kTutorialGlobal: `parent` is it or nests in it.
// An unknown parent answers false; level_family refuses it on its own.
bool loads_under_tutorial_global(u64 parent);

}  // namespace echo::dist
