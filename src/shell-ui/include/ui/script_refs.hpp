#pragma once
// SC-07: find references across every script graph of the level. One index over the graph store and the document,
// rebuilt only when the store's revision or the document's moves; Find references, Search scripts and the agent's
// script.refs all read it.
#include <echo/scripting/graph_commands.hpp>

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace echo::ui {

enum class ScriptRefKind : u8 { Sender, Listener, Use, Match };
const char* script_ref_kind_name(ScriptRefKind) noexcept;   // "sender", "listener", "use", "match"

// The label a script's host object reads as in every script reference: its reference label, else its name.
std::string script_host_label(const model::Document&, ActorId host);

struct ScriptRef {
    ScriptRefKind kind{};
    std::string   graph;        // empty for a stock row
    u32           node{};       // 0 for a stock row
    std::string   title;        // the node as the Graph panel titles it, or what raises or hears a stock event
    ActorId       host{};       // the object hosting the graph (or the stock component)
    std::string   host_label;   // that object as ObjectRef names it; "Not attached" when there is none
    bool          stock{};      // a shipped script or a level component, not a graph of this level
    std::string   detail;       // what it matched: the event's name, the variable, the text
};

class ScriptRefIndex {
public:
    // Senders and listeners of the event `name` names: its full or local name, or its 16-digit hash.
    std::vector<ScriptRef> refs_for_event(std::string_view name) const;
    std::vector<ScriptRef> refs_for_event(u64 hash) const;
    std::vector<ScriptRef> refs_for_variable(std::string_view graph, std::string_view variable) const;
    // Node titles, event names and text values that hold `text`, ignoring case, across every graph; at most `limit`.
    std::vector<ScriptRef> search(std::string_view text, std::size_t limit = 200) const;
    // The event a node sends or hears first, by its hash, for the node menu's Find references: a lookup by its
    // shown name would merge every event the names table cannot name. nullopt when none.
    std::optional<u64> event_of(std::string_view graph, u32 node) const;
    std::string_view   event_name(u64 hash) const;

    struct Node {
        std::string              graph;
        u32                      id{};
        std::string              title;
        std::string              variable;
        std::vector<u64>         sends, listens;
        std::vector<std::string> texts;
        ActorId                  host{};
        std::string              host_label;
    };
    struct StockRow {
        ScriptRefKind kind{};
        std::string   title;
        ActorId       host{};
        std::string   host_label;
    };

private:
    friend ScriptRefIndex build_script_refs(const script::GraphStore&, const model::Document&, std::string_view map);
    ScriptRef row(const Node&, ScriptRefKind, std::string detail) const;
    std::vector<u64> events_named(std::string_view name) const;

    std::string                                     map_;
    std::vector<Node>                               nodes_;
    std::unordered_map<u64, std::string>            event_names_;
    std::unordered_map<u64, std::vector<StockRow>>  stock_;
};

// `map` is the session's map name (the one attaches are keyed by), never the event registry's: that one is the
// Document's map name, empty on a fresh stock level, where every graph would read "Not attached".
ScriptRefIndex build_script_refs(const script::GraphStore&, const model::Document&, std::string_view map);

// The index for the current store, document and map, rebuilt only when a revision or the map moves. The caller passes
// the document's revision (the controller's publishes count) and the session's map name.
class ScriptRefCache {
public:
    const ScriptRefIndex& get(const script::GraphStore&, const model::Document&, u64 document_revision, std::string_view map);
    int  builds() const noexcept { return builds_; }
    // script_refs_tests' must-fail: rebuild on every call, revisions or not.
    void set_rebuild_every_call_mutant(bool on) noexcept { every_call_ = on; }
    // Audit F5's must-fail: key on the event registry's map, as it once did.
    void set_registry_map_mutant(bool on) noexcept { registry_map_ = on; }

private:
    ScriptRefIndex         index_;
    const void*            store_ = nullptr;
    const model::Document* doc_ = nullptr;
    u64                    store_revision_ = 0, doc_revision_ = 0;
    std::string            map_;
    bool                   built_ = false, every_call_ = false, registry_map_ = false;
    int                    builds_ = 0;
};
ScriptRefCache& script_refs_cache();   // the one the Graph panel and script.refs share

}  // namespace echo::ui
