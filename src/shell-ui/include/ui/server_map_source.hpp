#pragma once
// What a game server must know of an exported map, read from the level files the export wrote, not from the document:
// so ids, places and walls are the ones a player's game really gets. Safe on a worker thread.
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <unordered_set>
#include <vector>

#include <echo/distribution/server_map_writer.hpp>
#include <echo/scripting/server_program.hpp>

namespace echo::ui {

inline constexpr std::string_view kUnheardZone = "No script on a server listens to this trigger zone, so the zone isn't in the server file.";

// The bytes of a level file as a player's game loads it: the map's own row, else the stock one; empty when there is none.
using LevelFile = std::function<std::vector<u8>(u64 type, u64 name)>;

struct SourceLevel {
    std::string id;     // "main" first, then each sublevel
    std::string name;   // "my_map"; the Quest one "my_map_lowspec"
};

struct ServerMapRequest {
    std::string              name, title, author, version{"1"}, made_with;
    std::string              stock;    // the stock level the map was made from; empty for a map from nothing
    std::vector<SourceLevel> levels;
    std::vector<std::string> loads;    // every level the map brings in while it runs, by the name it ships under. One that
                                       // `levels` lacks is read too: players wait for the ids of each
    LevelFile                file;
    std::vector<SourceLevel> quest_levels;   // empty: no Quest map was built along with it
    LevelFile                quest_file;
    std::function<std::string(std::string_view name)> settings;   // the text of the game's settings page of this name; empty: none
};

// The walls that come with an object's own model, not with the level.
struct ObjectWalls {
    std::vector<u64> files;       // CPhysicsResource names
    bool             on{true};    // at the start
};

// How an object's own moving-platform parts move it, `target` still empty.
struct ObjectMotions {
    std::vector<dist::server_map::Motion> rows;
    bool                                  left_out{};   // it has others, along a curve for example
    bool                                  on{};         // one of them runs from the start
};

struct ServerMapSource {
    dist::server_map::ServerMap map;       // `modes`, `balance` and the scripts are still empty
    script::ServerObjects       objects;   // zones, networked and solid objects for server_context
    std::map<u64, std::string>  target;    // level node id -> how the file names the object
    std::map<u64, dist::server_map::Other> placed;   // every object of the levels by its node id; `parent` is a node id here
    std::map<u64, ObjectWalls>  walls;     // by level node id; without what players carry, throw or break
    std::map<u64, std::vector<u64>> bodies;   // by level node id: the CPhysicsResource files of every object that has a body
    std::map<u64, ObjectMotions> motions;  // by level node id
    std::set<u64>               patterns;  // objects the game only makes copies of
    std::set<u64>               fixed;     // objects whose model, and with it their wall, is part of the level
    bool                        bot_paths{};   // the map has waypoints for computer players
    bool                        shots_stop_at_barriers{};   // a wall the maker placed lets shots through in the game, not on a server
    std::optional<Vec3>         disc_at;       // where the map's disc starts
    std::string                 disc_target;   // how the file names it
};

Result<ServerMapSource> server_map_source(const ServerMapRequest& request);

// The game's own scripts for a match. The objects with the spawner's are "gear" in the file.
inline constexpr u64 kArenaRules = 0x08317E89CC3AE611ull, kCombatRules = 0x6FA8CC9CD721A563ull, kCombatSpawnerScript = 0xE57332952E1CD478ull;

struct ScriptedObject {
    u64 script{};   // the game's script it runs, or the one its changed script came from
    u64 object{};   // level node id
};

// Lists the stands for guns, known by the game's script on them, so that a gun one player took is gone for the others too.
void add_gun_stations(ServerMapSource& source, std::span<const ScriptedObject> scripted);

// Names the objects a server's built-in rules send to (FORMAT.md section 5) by what they are in the level, wherever they came
// from. Returns the names `flow` can't do without and the map has no networked object for.
std::vector<std::string_view> name_for_rules(ServerMapSource& source, std::string_view flow, std::span<const ScriptedObject> scripted);

struct ServerScriptOnObject {
    u64                         script{};    // name hash, also the module its events carry
    u64                         object{};    // level node id
    std::string                 program;     // id in map.programs
    const script::ServerProgram* half{};
    dist::server_map::StartValues set;       // what the object gives its script to begin with
    u64                         component{dist::server_map::kScriptComponent};   // each script of an object after its first has a name of its own
};

// The caller has filled map.programs. Adds `run` in the given order and the shared variables the scripts use. `heard`: what the scripts use of each other and of the map; a trigger
// zone that no script listens to or names goes.
void add_scripts(ServerMapSource& source, std::span<const ServerScriptOnObject> scripts, const script::ServerContext& heard);

// Adds the walls of the objects that these scripts open, move or make copies of. Those of a script a server may leave out stay
// away: such a door would never open. `by_maker`: what all scripts of the maker do to objects (script::kSwitchesWalls ...), also
// those a server can't run. After mark_optional.
void add_object_walls(ServerMapSource& source, std::span<const ServerScriptOnObject> scripts, const std::map<u64, u32>& by_maker, const LevelFile& file);

// Answers what scripts ask of single objects: which components one has, and what the variables it keeps for itself begin with.
// Reads nothing when no script asks. An answer that can't be had is left out, never guessed. After add_object_walls.
void add_answers(ServerMapSource& source, const ServerMapRequest& level, std::span<const ServerScriptOnObject> scripts);

// Fills `required` with what the maker's own and changed scripts depend on. What only unchanged scripts of the game use stays
// out: the server's own rules cover those. What no server gives a script is told in a note instead, or the server would refuse
// the map. `flow`: see ServerMapModes. After add_object_walls.
void require_for_own_scripts(ServerMapSource& source, std::span<const ServerScriptOnObject> scripts, std::string_view flow);

// A server that lacks a step of an unchanged script of the game leaves that script out instead of refusing the map. Not so
// for `rules`, the maker's and changed scripts, and those one of these calls, reads or writes. After map.programs and `run` are filled.
void mark_optional(dist::server_map::ServerMap& map, std::span<const u64> rules);

// Every disc the maker added scores in every goal, beside the main one. `of_the_game`: the objects that the game's own level
// has; its further discs go on as they do there.
void let_discs_score(ServerMapSource& source, const std::unordered_set<u64>& of_the_game);

// Which of `kinds` (see kRunByScripts) this map is: the server's own `flow` for it, or "several_discs". Empty: none of them.
std::string_view kind_by_scripts(const ServerMapSource& source, std::string_view flow, std::span<const std::string_view> kinds, const std::unordered_set<u64>& of_the_game);

struct ServerMapModes {
    std::string gametype;      // the kind of match the map was made for
    std::string flow;          // who runs it: arena, combat_capture, combat_payload, social, scripts, relay
    u32         team_size{};   // what the maker set; 0: nothing
};

// Fills `modes` and `refused`: every kind of match (public, private, against computer players ...) the map can be hosted as.
// After add_scripts.
void fill_modes(ServerMapSource& source, const ServerMapModes& ask);

// Tells a server what it may know of the matches that these scripts run: when one waits, plays and is over, its score and clock,
// and when nobody may take the disc. Known by the variables the scripts write and the events they wait for; what they do in a
// way of their own is left out, never guessed. After fill_modes.
void fill_matches(ServerMapSource& source, std::span<const ServerScriptOnObject> scripts);

// Whether a script's server half sends the players back to the lobby, or an event that only the running script knows.
bool can_end_a_match(std::string_view program);

// A shared variable that a script sets from one of the map's settings begins with the map's value in each kind of match, not
// with the recorded one. `settings`: only what the maker changed. After fill_modes.
void start_as_the_settings_say(ServerMapSource& source, std::span<const dist::server_map::BalanceDoc> settings);

}  // namespace echo::ui
