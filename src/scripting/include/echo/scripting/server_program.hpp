#pragma once
// The server half of a map's script graphs, as programs a game server interprets (FORMAT.md section 10.3).
// The scripts of a map are cut together: server_context finds what they ask of each other, server_program writes one.
// Object references in the graphs are level node ids (actor_refs_to_nodeids), never ActorIds.
#include <echo/scripting/graph_commands.hpp>
#include <echo/scripting/script_module.hpp>

#include <filesystem>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <vector>

namespace echo::script {

using NodeGraph = AuthoredGraph;

struct ServerGap {
    NodeId      node;
    std::string why;   // a sentence for the maker
};

struct ServerParameter {
    u64     name{};   // its name's hash
    VarKind kind{};
};

// A variable all players see (a network variable) that the server half sets or reads by a set name.
struct SharedVar {
    u64                name{};
    VarKind            kind{};
    bool               written{};
    bool               instanced{};   // each object has its own; the key is made of the object too
    std::optional<u64> object;        // whose, if instanced: 0 the script's own; nullopt: worked out while the script runs
    u64                component{};   // 0: the script component
    friend auto operator<=>(const SharedVar&, const SharedVar&) = default;
};

// What a script does to an object's walls.
inline constexpr u32 kSwitchesWalls = 1, kMovesWalls = 2, kAnimatesObject = 4;
inline constexpr u32 kPlayersOnly = 8;   // a step that switches or moves it, which a server doesn't run
// Of a step of this type. `part`: the component it names; nullopt when that is worked out while the script runs.
u32 wall_use(std::string_view type, std::optional<u64> part);
// A step that only shows or plays something: text, light, material, animation, sound, effect. Each player's game does it by
// itself when its own copy of the script gets there; the step tells no other game.
bool only_shows(std::string_view type);
// A step that does something to players, objects or the match. Not a question, and not one that sets what all players share.
bool acts(std::string_view type);
inline constexpr const char* kObjectPorts[] = {"actor", "target", "object", "level", "component"};   // a step's object is the first one set

// An object a script asks something about that only the level can answer.
struct AskedObject {
    u64         object{};   // its name or level node id; 0: the script's own
    std::string variable;   // not empty: this variable holds it, and `object` is what the variable begins with
    friend auto operator<=>(const AskedObject&, const AskedObject&) = default;
};

// A variable an object keeps for itself (`localvars`), instead of the one all players see.
struct LocalVar {
    u64         name{};
    VarKind     kind{};
    AskedObject of;
    friend auto operator<=>(const LocalVar&, const LocalVar&) = default;
};

// A field of a component that a step reads from the level: the shared table with the server, data/scripts/component_values.tsv.
struct ComponentValue {
    std::string_view step, output;   // "*": the step uses it without being asked for it
    std::string_view type, field;    // "CR15TeamCR", its name in the field registry
    std::string_view kind;           // as in the server file: i, r, s, v; "s[]": a list
    u32              flag{};         // the field counts only with this one of component_flags
};
std::span<const ComponentValue> component_values();

struct AskedValue {
    const ComponentValue*      value{};
    std::optional<AskedObject> of;   // nullopt: worked out while the script runs
    friend auto operator<=>(const AskedValue&, const AskedValue&) = default;
};

struct ServerProgram {
    std::string              json;    // empty: the server has nothing to do with this script, or `gaps` says why there is none
    std::vector<std::string> needs;   // the server's steps it uses
    std::vector<SharedVar>   shared;
    std::vector<LocalVar>    locals;           // those it reads
    std::vector<AskedObject> asked_parts;      // objects whose components it asks for
    std::vector<AskedValue>  asked_values;     // the fields it reads from the level's components
    std::set<u64>            switched;         // objects it turns on or off, moves or holds, by level node id
    bool                     switches_own{};   // its own object is one of them
    bool                     switches_any{};   // one of them is worked out while the script runs
    std::map<u64, u32>       walls;            // kSwitchesWalls ... by level node id, 0 for its own object; also where json is empty
    std::map<AskedObject, u32> held;           // objects it turns on or off or moves that one of its variables holds; kSwitchesWalls ... or 0; also where json is empty
    std::vector<ServerGap>   gaps;    // steps of the server half no program can hold; not empty: json is empty
    std::vector<ServerGap>   notes;   // where the cut wasn't certain, or the server does it a little differently
};

struct MissingScript {
    u64                 script{};
    bool                no_graph{};
    std::vector<NodeId> steps;   // the gaps' nodes
};

// What the map knows about its objects, by level node id. Without it every object counts as one the server needs.
struct ServerObjects {
    std::set<u64> zones, networked, solid;
    std::set<u64> scripts;   // scripts (by name hash) that sit on such an object themselves
};

// A state of a script. The game runs its functions, named `prefix` + "enter", "exit", "update", "pause" or "resume".
struct ScriptState {
    u64 stack{};   // the state component that has it
    u64 name{}, prefix{};
};

// The states a module of the game names, in its order. Empty for all but a few scripts.
Result<std::vector<ScriptState>> script_states(const ScriptModule&);
// A step that changes a script's state or asks for it.
bool is_state_step(std::string_view type);

struct ServerContext {
    std::optional<ServerObjects> objects;

    std::set<u64> events;      // waited for by a server half or by the game's own rules
    std::set<u64> functions;   // in a server half
    std::set<u64> results;     // functions a server half takes a result back from
    std::set<u64> asked;       // variables a server half reads in another script
    std::set<u64> own;         // variables a server half reads in its own script
    std::set<u64> watched;     // objects a server half asks about
    std::set<u64> watched_own; // scripts whose server half asks about the object they sit on
    std::set<u64> lists;       // scripts whose server half reads a list
    bool          blackboard{};
    bool          every_event{}, every_variable{}, every_function{};   // one is asked for by a name worked out while running
    std::map<u64, std::vector<ServerParameter>> parameters;   // function -> its parameters, for calls from other scripts

    std::map<u64, std::vector<ScriptState>> states;   // by script
    std::set<u64> set_elsewhere;     // variables some script sets in another one
    bool          sets_any{};        // by a name worked out while running

    bool whole{};   // keep every step (comparisons only)
};

struct ServerScript {
    u64                      script{};   // name hash
    const NodeGraph*         graph{};
    std::vector<ScriptState> states{};
};

// The events the game's own rules listen to: the `request` rows of data/scripts/event_roles.tsv.
Result<std::set<u64>> server_request_events(const std::filesystem::path& event_roles_tsv);

// Fills `start` (its objects and events) with what the server halves of `scripts` use of each other, until nothing is new.
ServerContext server_context(std::span<const ServerScript> scripts, const NodeCatalog&, ServerContext start);

// The server half of one script of the map `context` was made for. Fails only for a graph with a node type the catalogue lacks.
Result<ServerProgram> server_program(const NodeGraph&, const NodeCatalog&, const ServerContext& context, u64 script = 0);

}  // namespace echo::script
