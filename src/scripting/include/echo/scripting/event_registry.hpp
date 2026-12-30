#pragma once

// One event model (SCRIPTING_V3 §9): every event a level can raise or hear, with who raises it and who
// listens. Pickers and the cross-reference panel read it; nothing here writes the document.

#include <filesystem>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include <echo_contracts.hpp>

namespace echo::script {

class GraphStore;
struct AuthoredGraph;

enum class EventSourceKind : u8 { TriggerEnter, TriggerExit, StockButton, ScriptSend, Engine, ModePhase, ScreenButton /*§8.6 only*/ };
struct EventSource  { EventSourceKind kind; ActorId actor; u64 asset; u64 node; std::string label; bool operator==(const EventSource&) const = default; };
struct EventListener{ u64 asset; ActorId host; u64 node; bool operator==(const EventListener&) const = default; };
// `stock`: a shipped script sends or listens for it (data/script_events.tsv), or the game's program or the server raises
// it (data/scripts/engine_events.tsv).
struct EventRef { u64 hash; std::string name; std::vector<EventSource> sources; std::vector<EventListener> listeners; bool map_scoped; bool stock = false;
                  bool operator==(const EventRef&) const = default; };
inline bool event_has_sender(const EventRef& e) noexcept { return e.stock || !e.sources.empty(); }

constexpr u32 event_kind_bit(EventSourceKind k) noexcept { return 1u << static_cast<u32>(k); }
std::string_view event_kind_label(EventSourceKind) noexcept;

// The install-independent tables the registry reads: event_roles.tsv and engine_events.tsv in data/scripts, and data/script_events.tsv.
struct EventTables {
    struct Role { u64 event; std::string name; std::string role; std::vector<u64> listeners; };
    std::vector<Role> roles;
    std::vector<u64>  stock_events;   // every event a stock script sends or listens for
    std::vector<u64>  stock_sent;     // the ones a stock script sends (main_loop_enter and the other state entries)
    std::vector<u64>  engine_sent;    // the ones only the game's program sends: a goal, a changed network variable
    std::vector<u64>  unnamed;        // rows marked `named no`: the game's symbols hold no name for them
    std::vector<u64>  raised;         // engine_events.tsv: known as sent once the map mentions them, offered in no list
};

// What the editor calls an event the table marks `named no` (stock network sends no symbol names), never its hash.
inline constexpr std::string_view kUnnamedNetworkEventLabel = "unnamed network event";
// What the editor calls any other stock event no symbol table names, never its hash.
inline constexpr std::string_view kUnnamedEventLabel = "unnamed event";

// Every catalogue send that names an event, and the port naming it (census: DLL_BIND_PORTS.tsv; the other *Send*
// classes carry metrics, stats, invites or sound events, never a script event). The stock rules send their requests
// through R15NetSendEventNode `name` (08317e89: nevt_round_restart, 6 sends) and SendEvent `event` (08317e89, once).
// SendTaggedEvent reaches every actor with the tag; the two UI sends deliver `evt` / `eventname` to a named component
// of an actor. Of the 261 stock gamemode scripts one names R15LayoutForwardEventNode and none the other two
// (palette.tsv), but nothing stops a graph from sending a request through them.
inline constexpr std::pair<std::string_view, std::string_view> kEventSendPorts[] = {
    {"SendEventGlobalNode", "name"}, {"SendEventNode", "name"},
    {"R15NetSendEventNode", "name"}, {"SendEvent", "event"},
    {"SendTaggedEventNode", "event"}, {"R15UIPage2ElementSendEventNode", "evt"},
    {"R15LayoutForwardEventNode", "eventname"}};
// The kEventSendPorts port through which `node_type` names the event it sends; empty when it sends no script event.
std::string_view event_send_port(std::string_view node_type);
Result<EventTables> load_event_tables(const std::filesystem::path& data_dir);

class EventRegistry {   // rebuilt on document change; O(rows) build, O(1) lookup by hash
public:
    const EventRef* find(u64) const;  std::span<const EventRef> all() const;
    std::vector<const EventRef*> filtered(EventSourceKind) const;
    u64 mint(std::string_view map, std::string_view local_name);   // rad_hash("<map>/<local_name>"), refuses collisions
    // `base`, else base_2, base_3, ...: the first local name mint(map, name) would accept. Empty when the name is
    // not valid or the first thousand are taken.
    std::string free_local_name(std::string_view map, std::string_view base) const;

    // appended: building. `graphs` may be null (no authored graphs).
    void rebuild(const model::Document&, const GraphStore* graphs, std::string_view map, const EventTables&);
    std::vector<const EventRef*> filtered_mask(u32 kind_mask) const;   // any source of a kind in the mask
    std::string_view map() const noexcept { return map_; }
    const std::string& last_refusal() const noexcept { return refusal_; }   // why the last mint returned 0
    // An event the project keeps by name (map_scoped): a minted "<map>/<local>", or a bare name a mode part
    // listens to. `full_name` must still derive `hash`. Refused (false, last_refusal) when it does not or the
    // hash already names another event.
    bool restore(std::string_view full_name, u64 hash);

private:
    EventRef& entry(u64 hash);

    std::vector<EventRef>           events_;
    std::unordered_map<u64, size_t> index_;
    std::string                     map_;
    std::string                     refusal_;
};

// What a person reads for the event: its name, never its hash.
std::string event_shown_name(const EventRef&);

// The event a person means by `text`: its whole name, or the part after "<map>/" of one. An event something sends
// wins over one nothing sends. Several left: no event, and their names in `choices`.
struct EventMatch {
    const EventRef*          event{};
    std::vector<std::string> choices;
};
EventMatch event_by_name(const EventRegistry&, std::string_view text);

// The names script_debug_names lists for events no shipped script spells: every event `project` keeps.
// Code generation, the save budget and the export check all read this list; `project` may be null.
std::vector<std::pair<u64, std::string>> project_event_names(const EventRegistry* project);

// The engine subscribes a script to an event by name: a shipped script's spelling, else one the project keeps.
bool event_has_name(u64 event, const EventRegistry* project);

// The events `graph` listens to whose literal carries their name: a script brought from another project spells its own.
std::vector<std::pair<u64, std::string>> literal_event_names(const AuthoredGraph& graph);
// Writes the project's names into the event literals of a script that leaves the project.
void name_event_literals(AuthoredGraph& graph, const EventRegistry& project);

struct UnnamedListen { u64 node; u64 event; };
// Every event an OnEvent node of `graph` listens to that neither its literal nor event_has_name spells; code generation refuses
// each one (SCR.CODEGEN.EVENT_NAME_UNKNOWN).
std::vector<UnnamedListen> unnamed_listened_events(const AuthoredGraph& graph, const EventRegistry* project);

}  // namespace echo::script
