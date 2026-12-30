#pragma once
// The file that tells a game server how to run a map: `<map>.server.json`, format in tools/server-map/FORMAT.md.
// Plain data in, the file's bytes out: no globals, no file access, so an export worker can call it.
// ui/server_map_source.hpp fills a ServerMap from an exported level.
#include <array>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <echo_contracts.hpp>

namespace echo::dist::server_map {

// A sentence for the maker, with what it is about; 0 = nothing to show.
struct Note {
    std::string text;
    u64         object{};   // level node id
    u64         script{};   // name hash
    u32         node{};     // in the script's graph
};

// Where an object stands when its level loads, in the world: sublevels share the origin.
struct Place {
    Vec3 position{};
    Quat rotation{0.f, 0.f, 0.f, 1.f};
    Vec3 scale{1.f, 1.f, 1.f};
    u64  parent{};   // the name of the object it hangs on; 0: none
};

struct Object {
    u64              name{};     // as a client looks it up: the name after renaming
    u32              count{1};   // instances
    std::vector<u16> handles;    // filled by number_handles
    u64              own_name{};   // before renaming; some stock lists have this one, and clients find both
    std::optional<Place> place;
    u64              parts{}, kind{};   // what it is made of, without and with its scripts; 0: not known. Only pair_ids reads these
};

// An object without a network number that a script stands on or names, or that another one hangs on.
struct Other {
    u64         name{};
    std::string level;
    Place       place;
};

struct Level {
    std::string         id;     // "main" first
    std::string         name;
    std::string         use;    // a list the server has itself, instead of `objects`
    std::vector<Object> objects;   // in the order of the level's network id table
};

struct EntryRef {
    std::string level{"main"};
    u32         entry{};
    std::optional<u32> instance;
};

enum class VarType : u8 { Int, Real, Bool, Hash, Raw };
enum class Writer : u8 { None, Core, Mode };

inline constexpr u64 kScriptComponent = 0x6AEA99EEB2BAB6C4ull;   // ncaScript

struct Var {
    u64         key{};       // 0 with `target`: worked out by write()
    VarType     type{VarType::Raw};
    Writer      writer{Writer::None};
    std::string part;        // with Core: clock, score, rounds, respawn, teams
    u64         raw{};
    bool        versioned{};
    std::string target;      // a variable of one object: whose ...
    u64         var{};       // ... and its plain name
    std::string label;
    u64         component{kScriptComponent};   // of `target`: the script that shares it
};

struct Reflex {
    u64                symbol{}, module{};
    std::string        target;
    std::optional<u32> track_point;   // instead of an event
    u64                key{}, raw{};
};

struct Box { Vec3 centre{}; Quat rotation{0.f, 0.f, 0.f, 1.f}; Vec3 half{}; };
struct Shape { bool sphere{}; Box box; f32 radius{}; };

struct GoalZone { u32 n{}; Vec3 centre{}; f32 radius{}; };   // a throw from inside it, and not inside one of a lower number, is in zone n
struct Goal {
    std::string      id, defended_by;   // blue, orange, none
    Box              box;
    Vec3             zone_centre{};
    std::vector<f32> zones_from_m;
    std::string      target;   // the goal's object, as on a zone
    bool             any_disc{};   // every disc can score here
    std::vector<std::string> scored_by;   // else these, as targets; empty: the main disc alone
    std::vector<GoalZone> zones;       // only where zone_centre and zones_from_m can't say it
};
struct DiscSpawn { u32 value{}; Vec3 at{}; };
struct Zone {
    std::string id;
    bool        on{true};
    Shape       at;
    std::string target;      // a target, or actor/<hash>
    u64         enter{~0ull}, leave{~0ull};
    u64         component{};   // the name of the trigger component that sends them; 0: not known. A component's shapes are one zone.
    bool        players{true}, discs{};   // whom it notices; discs: and every loose object that zones can see
};
struct TrackPoint { u32 n{}; f32 m{}; Vec3 at{}; std::string kind; u64 says{~0ull}; };   // `says`: the event scripts hear when the payload gets there
struct Track { std::vector<TrackPoint> points; std::optional<f32> speed_mps, accel_mps2, auto_mps, back_after_s, back_factor, back_per_defender; std::vector<f32> attacker_factor; };
struct Breakable { std::string id; u32 slot{}; std::string target, level{"main"}; f32 health{}; u32 back_after_ms{30000}; Box box; f32 offset_z{}; u64 key{}; u64 object{}; /* level node id */ };
struct Station { std::string target, kind{"gear"}; std::vector<u64> keys; };

// A body of the walls, in the level's space. With a target it belongs to an object that opens or moves.
struct Body {
    std::vector<Vec3> vertices;
    std::vector<u32>  triangles;   // three each
    bool              objects_pass{};
    std::string       target;
    bool              on{true};
    u64               object{};    // level node id, for notes
};

// A straight way an object goes while a script has this part of it switched on.
struct Motion {
    std::string target;
    u64         part{};
    Vec3        from{}, to{};
    f32         speed{};             // metres a second
    std::string repeat{"once"};      // or back_and_forth, again
    f32         wait{};              // seconds, before it leaves `from`
    Vec3        spin{};              // degrees a second about the object's own axes
    bool        on{};
    u64         says{~0ull};         // the event scripts hear when it is there; only a way gone once has one
    bool        with_parent{};       // the way goes along with what the object hangs on
    bool        turns_only{};        // the object stays where it is and only spins
    bool        stays_on{};          // at the end of a way gone once it isn't switched off
    f32         begins_at{};         // how much of a repeated way is behind it at first, 0 to 1
};

struct Loose {
    std::string       id, level{"main"};
    u32               entry{};
    Vec3              at{};
    Quat              rotation{0.f, 0.f, 0.f, 1.f};
    std::vector<Vec3> hull;
    u64               object{};   // level node id
    std::string       target;     // scripts place and throw it by this
    bool              disc{};     // it can score, and without a hull it has the shape of the game's disc
    bool              seen_by_zones{};   // zones that notice discs notice it, as its physics file says
    u32               server_after_ms{};     // so long after its player let go the object belongs to the server again; 0: never
    std::optional<u32> home_after_ms;    // lying about for so long it goes home; 0: never; none: after the usual 5 minutes
    std::optional<u32> touch_entry;      // its number in touch messages, where that isn't `entry`
};

struct Program { std::string id, json; std::optional<u64> from; bool changed{}; };
using StartValues = std::vector<std::pair<std::string, std::string>>;   // a script's variable, its value as JSON: {"i":5}
struct Run { std::string program; u64 module{}; std::string target; std::vector<std::string> gametypes; StartValues set; bool optional{}; u64 component{kScriptComponent}; };   // `component`: which of the object's scripts it is
struct Component { u64 type{}, name{}; };
struct Parts { u64 object{}; std::vector<Component> has; };   // everything an object is made of
struct Local { u64 object{}, name{}; std::string start; };     // a variable an object keeps for itself, its value as in StartValues
struct ObjectList { u64 object{}, component{}, type{}, most{}; std::vector<std::string> start; };   // a list a level gives an object
struct BitField { u64 object{}, component{}; std::vector<u64> names; };   // the names of its bits, the lowest first
struct ComponentFields { u64 object{}, type{}, name{}; std::vector<std::pair<std::string, std::string>> fields; };   // what the level gives a component; a value as in StartValues, or a list of such
struct BoardValue { u64 name{}, type{}; std::string start; bool fixed{}; };   // `type`: the name hash of INT, FLAG ...; fixed: no step can change it
struct Blackboard { u64 object{}, component{}; std::vector<BoardValue> values; };
struct Missing { u64 script{}; std::vector<std::string> targets; bool no_graph{}; std::vector<std::string> steps; std::string text; };

// One kind of match. `start` holds the variables that begin with another value than in `streams`.
struct Mode {
    std::vector<std::string> gametypes;
    std::string              flow, instead;
    std::vector<std::string> parts, takes;
    std::vector<std::pair<u64, u64>> start;   // key, raw
    u32                              team_size{};   // players in a team; 0: the map doesn't say
};

// What a server may know of a match that scripts run, FORMAT.md section 10.9. 0 and empty: not known.
struct MatchTest { u64 key{}; std::string how, value; };   // is, is_not or unlike; the value as JSON
using MatchWhen = std::vector<MatchTest>;                   // all have to hold
struct Teams { u64 blue{}, orange{}; };
struct MatchLock { std::string object; MatchWhen when, loose_after; };
struct Match {
    std::vector<std::string> gametypes;
    MatchWhen                waits, plays, over, own_goals, rules_screen;
    u64                      state{}, clock{}, rounds_played{};
    Teams                    score, rounds;
    Teams                    goal_for, won_by;   // events
    u64                      over_event{}, restart_event{};
    std::vector<MatchLock>   locks;
};
struct Refused { std::vector<std::string> gametypes; std::string text; };   // kinds of match the map can't be played as

struct BalanceDoc { std::string name, json; };   // only what the maker changed

struct ServerMap {
    std::string name, title, author, version{"1"}, made_with;
    std::string                     note;     // a sentence for whoever reads the file
    std::vector<Level>              levels;
    std::map<std::string, std::vector<EntryRef>> targets;
    std::optional<EntryRef>         disc;
    std::optional<u32>              disc_touch_entry;   // as `Loose::touch_entry`
    u64                             disc_name{};
    std::vector<Other>              others;
    std::vector<std::vector<Var>>   streams{1};   // one for each row of the level's CR15NetVarCR, or players load for ever
    std::vector<Reflex>             reflexes;
    std::vector<BalanceDoc>         balance;
    std::vector<Goal>               goals;
    std::vector<DiscSpawn>          disc_spawns;
    std::vector<Zone>               zones;
    std::vector<Shape>              capture;
    std::optional<Track>            track;
    std::vector<Breakable>          breakables;
    std::vector<Station>            stations;
    std::vector<Body>               collision;
    std::vector<Loose>              loose;
    std::vector<Motion>             motions;
    std::vector<Program>            programs;
    std::vector<Run>                run;
    std::vector<Missing>            missing;
    std::vector<Parts>              parts;     // of the objects a script asks
    std::vector<Local>              locals;    // those a script reads
    std::vector<ObjectList>         lists;     // in the level's order
    std::vector<BitField>           bits;
    std::vector<ComponentFields>    values;    // those a script asks for, in the level's order
    std::vector<Blackboard>         blackboards;
    std::vector<Mode>               modes;
    std::vector<Match>              matches;   // one for each of `modes` that scripts run
    std::vector<Refused>            refused;
    std::set<std::string>           required;   // "places/1" ...: a server without it must not host the map
    std::vector<Level>              quest;    // the built Quest map's lists; empty: no Quest row
    std::string                     no_quest; // ... and why, a sentence
    std::vector<Note>               notes;    // what the reader of the level already has to say
};

struct Written {
    std::string       json;
    std::string       pc_only;   // why Quest players can't join, a sentence; empty: they can
    std::vector<Note> notes;
};

// Objects of `stock` keep the handles they have there, all others take the next free ones; the low 12 bits are unique. `stock` is empty for a
// map from nothing, which counts from 001b, after the players' level.
Status number_handles(std::vector<Level>& levels, std::span<const Level> stock);

// The key of a network variable each object has its own of ("instanced"). `level` is the one the object stands in.
u64 instanced_key(u64 level, u16 handle, u64 variable, u64 component = kScriptComponent);

// For each object of a Quest level its place in the PC level's list; none for an object only Quest has. The game's own Quest
// levels give most objects other names than on PC, so what has no namesake is found by what it is made of and where it stands.
std::vector<std::optional<std::size_t>> pair_ids(const Level& pc, const Level& quest);

// Cuts triangles until each covers at most `cells` 2 m cells, and bodies until each has at most 65,535 vertices.
// The points are whole centimetres afterwards.
std::vector<Body> fit_collision(std::span<const Body> bodies, std::size_t cells = 4096);

// Refuses a map with more objects of a kind than a server takes. Needs no scripts, so an export can ask before it reads them;
// how many trigger zones a server watches is known only afterwards.
Status check_counts(const ServerMap& map);

Result<Written> write(const ServerMap& map);

}  // namespace echo::dist::server_map
