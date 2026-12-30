#pragma once
// Starter graphs (SCRIPTING_V2_PLAN SC8): ready-made level graphs in data/templates/graphs that AUGMENT the
// stock rules (audit F1). The rules script keeps running countdown, scoring and round flow; a round-ending
// starter only sends the gametype's round-end request, which that rules script alone hears (I7).
// starters.tsv lists each starter, its parameters (which node literals they set) and each gametype's request.
#include <echo/scripting/graph_commands.hpp>
#include <echo/scripting/proof_ledger.hpp>
#include <echo/scripting/screen_nodes.hpp>
#include <echo/scripting/target_sets.hpp>
#include <echo/scripting/user_patterns.hpp>

#include <filesystem>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace echo::script {

struct StarterTarget {
    u32                  node{};
    std::string          port;
    std::vector<Literal> team_values;   // a team parameter's target: the value for blue, then for orange
};

struct StarterChoice {
    std::string            label;   // what the dropdown and the agent arg say
    Literal                value;
    std::optional<Literal> orange;  // <blue>/<orange>: the pattern's team param picks the member
};

struct StarterParam {
    std::string                name;
    PinType                    type{};
    std::optional<Literal>     fallback;   // empty: the author must give it (an actor, a position)
    std::optional<double>      minimum;    // Int and Real only
    std::vector<StarterTarget> targets;
    bool                       team{};     // Int 0 (blue) or 1 (orange); each target takes its own value per team
    bool                       screen{};   // each target is a screen node's actor port; the arg's binding sets all its ports
    bool                       item{};     // a game catalogue item id (a Symbol); no default
    bool                       player{};   // Int 0 (local) or 1 (host); each target's two values are the nodes that may feed its data input
    std::string                object_kind; // actor params: the object kind a fix may add when the arg is unset (kind=)
    std::vector<StarterChoice> choices;  // choice and trigger params: the only values it takes (choices=)
    bool                       trigger{};  // each target is an On Start node: 0 keeps it, an event makes it an On Event for that event
    std::string                value_class;  // value params (class=): the R15Net read node each target's name port is on
    bool                       own_value{};  // a mode's own value name (N1); the caller hashes it with the part's team
    bool                       request{};    // an event that must be one of the mode family's requests
    bool                       sound{};      // a sound event's name, stored as its Wwise id; no default (3.12)
    std::string                gear_slot;    // gear params (slot=): the mp_equipment list its choices are, by name
    bool                       actors{};     // a list of objects: each target node is repeated once per object, chained after itself
    bool                       rows{};       // flash_rows: the ticked objects, turned into target-set rows by a FlashRowsFn
};

// A starter made of several graphs (Goal flash, GOALFLASH-V3 §4.7): `part <starter> <role> <graph>` rows. A part takes
// each parameter at the same <node>:<port> targets where it has that node and port.
struct StarterPart {
    std::string   role;
    AuthoredGraph graph;
};


struct Starter {
    std::string               key, title, sentence;
    bool                      ends_round{};   // its Send Event Global nodes carry the gametype's round-end request
    AuthoredGraph             graph;
    std::vector<StarterParam> params;
    std::vector<std::string>  gametypes;      // a pattern's gametypes; empty: every one
    bool                      mine{};         // one of the user's own patterns (SC-09), keyed "my:<file stem>"
    std::string               file_text;      // mine: the .ecgraph, read again with the open map's names on insert
    std::vector<StarterPart>  parts;
    std::vector<u32>          state_steps;    // `state` row: they keep its state for players who join later; scripts from before 0.3.1 lack them
};

// The Wwise id a `sound` param stores for a sound event's name: FNV-1 32 over the lower-cased name, the rule of
// quest::wwise_name_id (sound_refs.hpp:20), which scripting does not link. fw_parts_tests' sound_id row pins them equal.
u64 sound_name_id(const std::string& name) noexcept;

// A value param left unset when another param (the team pair) writes the same port: that write stands.
bool param_optional(const Starter&, const StarterParam&) noexcept;
// The param is an event the part waits for: not a value's name, and not an event the part sends itself.
bool param_hears_event(const Starter&, const StarterParam&) noexcept;

struct RoundEndRequest {
    std::string gametype;
    std::string name;   // the request event; empty when the gametype has none
    u64         hash{};
    std::string none_reason;
};

struct StarterLibrary {
    std::vector<Starter>         starters;
    std::vector<RoundEndRequest> round_end;
    std::vector<Starter>         patterns;    // patterns.tsv, when the folder has one
    std::vector<std::string>     problems;    // "<manifest> line <n>: <why>." for each row skipped; a bad row drops only its own starter

    const Starter*         find(std::string_view key) const noexcept;
    const Starter*         find_pattern(std::string_view key) const noexcept;
    const RoundEndRequest* request_for(std::string_view gametype) const noexcept;
};

// Reads <folder>/starters.tsv and its graphs, and <folder>/patterns.tsv with its graphs when present; every parameter target must name a node and port the catalogue
// can set, and a round-ending starter must have a Send Event Global node. A row that breaks a rule drops its starter and lands in
// `problems`; the load fails only when a manifest is missing or lists no loadable starter. An actor parameter may also set a
// Symbol port: the object's level node id, which stock passes those ports from an actor variable's nodeid.
Result<StarterLibrary> load_starters(const std::filesystem::path& folder, const NodeCatalog&);

struct StarterOffer {
    const Starter* starter{};
    bool           available{};
    std::string    sentence;   // why it is not offered on this gametype, or the starter's own sentence
};
std::vector<StarterOffer> starters_for(const StarterLibrary&, std::string_view gametype);

struct StarterArg {
    std::string                  name;
    Literal                      value;
    std::optional<ScreenBinding> screen;   // a screen parameter's binding; `value` is then unused
    std::vector<Literal>         objects;  // an actors parameter's objects, in order
};

// An actors parameter repeats its nodes once per object; past this many objects the graph would pass ~200 set nodes,
// so the instance takes the first ones and starter_warnings names the rest.
inline constexpr std::size_t kStarterObjectCap = 32;
struct StarterWarning {
    std::string code;   // SCR.STARTER.OBJECT_CAP
    std::string text;
};
// What instantiate_starter quietly trims, worded for the author: an actors parameter given more than kStarterObjectCap objects.
std::vector<StarterWarning> starter_warnings(const Starter&, std::span<const StarterArg>);

// The starter's graph for `gametype`: the round-end request filled in, then each parameter set from `args`
// or its default. Refuses an unknown starter or parameter, a gametype with no round-end request for a
// round-ending starter, a missing required parameter, and a value below its minimum (a round that ends at
// once kills the match).
Edit instantiate_starter(const StarterLibrary&, const NodeCatalog&, std::string_view key, std::string_view gametype,
                         std::span<const StarterArg> args = {});

// Goal flash (GOALFLASH-V3 §4.5, §4.7, R3-1). One instantiate makes the core graph (relays, lasers, tint), K room-light
// shards and, when objects are ticked, K' objects shards. Every graph hears the same minted relay events and sets its own
// colour variables from the team colour on each listener chain; the [ON, Delay, OFF, Delay] block repeats `blinks` times
// with no trailing Delay. Light restores are left to the data rule (TargetSet::restore_scale unset).
struct FlashTarget {
    ObjectRow row;
    bool      laser{};   // a flash_first colour (the goal lasers): the core blinks it
};
using FlashRowsFn = std::function<std::vector<FlashTarget>(std::span<const Literal> objects)>;
struct FlashGraph {
    std::string   suffix;   // "" for the core, "_lights_2of3", "_objects_1of2"
    AuthoredGraph graph;
    std::size_t   nodes{};  // projected_set_nodes at the level's light count
};
struct FlashMade {
    std::vector<FlashGraph> graphs;    // the core first
    std::string             refusal;   // SCR.STARTER.FLASH_NOTHING, SCR.SET.TOO_LARGE or a parameter's reason
    std::string             status;    // "room lights in 3 parts, largest 572 nodes of at most 1200"
    std::vector<StarterWarning> warnings;   // SCR.STARTER.PATH_UNSUPPORTED: ticked objects left out (ExpandRules::unsupported_paths)
};
FlashMade instantiate_flash(const StarterLibrary&, const NodeCatalog&, std::string_view key, std::string_view gametype,
                            std::span<const StarterArg> args, std::size_t runtime_lights, const FlashRowsFn&, const ExpandRules&);

namespace detail {
enum class FlashMutant : u8 { None, TeamSwap, BlinksFixed3, RowsAllSmpc, ShardOwnRelay, ShardNoColourVar, TintRestore1, PropsKept,
                              CapOnlyAtExport, LightUnsaturated };
void set_flash_mutant(FlashMutant) noexcept;
}  // namespace detail

// Patterns (S3 P8): small graphs inserted INTO an open graph as one edit (score on an event, a round timer...).
// patterns.tsv rows: pattern <key> <graph> <round_end|object> <gametypes|*> <title> <sentence>, and param rows as
// in starters.tsv with more types: event (a Symbol: an event name or 0x<hash>), team (blue|orange; each
// target is <node>:<port>=<blue value>/<orange value>), text (a String) and screen (no default; each target is
// <node>:<actor port> of a screen node, and the arg's ScreenBinding sets actor, component and element). An actor param may carry an eighth column kind=<object kind>. Starters and patterns take choice (a Symbol from a fixed list) and trigger (a Symbol choice whose 0 keeps an On Start entry and whose events turn it into an On Event) params, whose eighth column is choices=<label>:<value>|... and whose default is a label. An item param is a game catalogue item id (a Symbol, no default). A choice value may be <blue>/<orange>, the member the pattern's team param picks; on a round_end pattern the value 0x0 keeps the family's round-end request. An own_value param is a mode's own value name, a Symbol the caller hashes (own_value_hash with the part's team) onto each target's name port. A request param is an event the caller checks is a request of the mode's family. A team param whose target is - only picks members (of a value, an own value or a choice). A value param is a published or own value's net-name hash (a Symbol); its eighth column class=<R15NetInt|R15NetReal> names the read node each target is on. A player param is local|host; each target is <node>:<port>=<local node>/<host node>, the node whose output feeds that data input. A pattern's actor param refuses an unset object. A pattern graph numbers its nodes 1..n.
std::vector<StarterOffer> patterns_for(const StarterLibrary&, std::string_view gametype);

struct PatternInsert {
    Edit             edit;
    std::vector<u32> nodes;   // the inserted ids, by the pattern's node id: nodes[k - 1] is pattern node k
};
// The pattern instantiated as instantiate_starter does, then added to `into` with fresh ids, its top-left node at
// (x, y), its variables renamed where `into` already has the name. Refuses an opened stock script's graph.
PatternInsert insert_pattern(const StarterLibrary&, const NodeCatalog&, const AuthoredGraph& into, std::string_view key,
                             std::string_view gametype, std::span<const StarterArg> args, float x, float y);

struct PatternStatus {
    Proof                 tier{Proof::Unchecked};
    std::vector<ProofGap> gaps;       // by the pattern's node ids
    std::string           sentence;   // the badge's words; for unchecked, the P10 warning naming each gap
};
// The pattern's graph as it ships, generated and checked against `ledger`; unavailable when it does not generate.
PatternStatus pattern_status(const Starter&, const NodeCatalog&, const ProofLedger&);
// The pattern's graph generated with the level's document, as the export compiles it, judged by `ledger`. A graph
// that binds the level's objects (a screen, a trigger) only compiles here, not in pattern_status's empty level.
PatternStatus placed_status(const Starter&, const NodeCatalog&, const model::Document&, const ProofLedger&, const EventRegistry* events);
// The status of one placed instance: `nodes` of `graph` (the inserted pattern and any gate added with it) generated
// with the level's document and judged by the ledger; gaps carry graph node ids. Parameters change source forms
// (seconds 0 is lit0, not lit), so this, not the template's status, is what an insert reports.
PatternStatus inserted_status(const Starter&, const AuthoredGraph& graph, std::span<const u32> nodes, const NodeCatalog&,
                              const model::Document&, const ProofLedger&, const EventRegistry* events);

// My patterns and graph files (SC-09). The writers, the readers and the stock gate are in user_patterns.hpp.

// `piece` (an imported graph file, or one of my patterns read with the open map's names) added to `into` through
// insert_pattern, so every node, comment and reroute gets a fresh id and the whole insert is one edit. Every node is
// kept, a type the catalogue lacks included: it shows as Unavailable with its reason, never dropped.
PatternInsert insert_graph(const NodeCatalog&, const AuthoredGraph& into, const AuthoredGraph& piece, float x, float y);

// Replaces the library's own patterns (`mine`) with the .ecgraph files in `folder`, by file name. A file that does not
// read lands in `problems` and drops only itself; a missing folder means none yet. Their object references are left
// unset here, since no map is open: the panel reads `file_text` again with the open map's names when it inserts one.
void load_user_patterns(const std::filesystem::path& folder, StarterLibrary&);

// The clipboard's graph text. Nodes copied out of a graph that graph_share_refusal refuses carry its derived_from
// mark as a first line, so a paste knows where they came from (N2).
struct ClipboardGraph {
    AuthoredGraph              graph;
    std::optional<std::string> derived_from;   // the stock script's name
    std::vector<std::string>   unresolved;     // as GraphFile::unresolved, when it was copied in another map
};
// `map` tells the open map from every other one. With it the text carries the objects' names: pasted into another map
// they are found by name as read_graph_file does, pasted into the same map they keep their ids.
std::string            clipboard_text(const AuthoredGraph& clip, const std::optional<std::string>& derived_from, std::string_view map = {},
                                      const ObjectNameOf& = {});
Result<ClipboardGraph> parse_clipboard(std::string_view, std::string_view open_map = {}, const ObjectByName& = {});
// A graph's derived_from mark (N2). Graphs live in the GraphStore, not as Document resources, so the mark is keyed
// (ScriptGraph, rad_hash(graph name)). Its stock_type stays 0, a type no shipped row has, so the publisher's
// derived-copy routing (which matches a mark to the row it ships as) never takes it for a duplicated asset.
model::DerivedMark graph_derived_mark(std::string_view graph, std::string_view stock_source);
bool               graph_marked(const model::Document&, std::string_view graph);
// A marked payload is never refused: no script node is restricted. Pasted into a graph with no stock
// content and no mark yet, the target takes the payload's mark, journaled in the paste's own undo step, so Export
// graph and Save as my pattern refuse it until D11. nullopt: the paste changes no mark.
std::optional<model::DerivedMark> paste_mark(const ClipboardGraph&, std::string_view target_name, const AuthoredGraph& target,
                                             bool target_marked);

namespace detail {
enum class PatternMutant : u8 { None, StatusIgnoresGaps, ParamNotApplied, InsertKeepsIds, ScreenParamDropsElement, StatusFromTemplate, UnsetActorAccepted, BadRowFailsList,
                                DropUnavailable, IdsNotNames, RawInsert, StockExport, ProvenanceOnly, PasteUnmarked, LibrarySkipMine,
                                PasteDropsMark, GearAnyValue };
void          set_pattern_mutant(PatternMutant) noexcept;
PatternMutant pattern_mutant() noexcept;
}  // namespace detail

}  // namespace echo::script
