#pragma once
// MCP_DESIGN 10 (A5): what the script read kind and the graph.* ops share: the services a headless rig replaces,
// the per-script verdicts the Stock Scripts panel shows, and the editability rule the graph panel applies.

#include <functional>

#include <echo/scripting/event_registry.hpp>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <echo/mcp/json.hpp>
#include <echo/scripting/graph_commands.hpp>
#include <echo/scripting/proof_ledger.hpp>
#include <ui/controller.hpp>
#include <ui/stock_lift_service.hpp>
#include <ui/stock_scripts.hpp>
#include <ui/symbol_choices.hpp>

namespace echo::agent {

// The editor installs the Shell-bound map name (the Play panel's export name); every other default is the
// editor's own shared service.
struct ScriptServices {
    std::function<std::string(const ui::EditorController&)> map_name;
    std::function<const script::NodeCatalog*()>              node_catalog;
    std::function<const ui::StockScriptCatalog*()>           stock_catalog;
    std::function<ui::StockLifts()>                          lifts;
    std::function<void(u64)>                                 request_lift;
    std::function<const script::ProofLedger&()>              proof_ledger;   // the palette's proof column
};
void                  set_script_services(ScriptServices);
const ScriptServices& script_services();

std::string                 script_map_name(const ui::EditorController&);
const script::NodeCatalog*  script_node_catalog();
const script::ProofLedger&  agent_proof_ledger();

// One stock script the level runs, as the Stock Scripts panel judges it.
struct ScriptVerdict {
    u64         asset{};
    std::string verdict;     // equivalent | differ | refused | pending
    std::string why;         // why it is not editable; empty when it is
    std::string role, category;
    bool        editable{}, on{};
    std::string host_copy;   // what a custom host copy's export would say about it; empty when the map is not one
    std::shared_ptr<const script::StockLift> lift;
};
std::vector<ScriptVerdict> script_verdicts(const ui::EditorController&);

// "0x<hex>" or a decimal asset hash; nullopt for a graph name.
std::optional<u64> script_asset_of(std::string_view name);
// An event param as the agent gives it (FWR-96): the name the GUI shows, in any case, or "0x<hash>" as the exact
// reference. A persisted "unnamed event #n" arrives as "0x<hash>" (op_registry's substitute). nullopt: no such name,
// a name two events share, or a malformed or zero hash.
std::optional<u64> event_of(const ui::EditorController&, std::string_view text);

// The events the game and this level know (SCRIPTING_V3 9): engine names, the event tables, the level's triggers
// and buttons, and the project's minted events. Authored graphs are left out: their literals are what an edit is
// checked against. Main thread; rebuilt when the document publishes or the map changes.
// Authored graphs' sends and listens included; event.mint adds to it.
script::EventRegistry& level_events(const ui::EditorController&);

// The choices a graph symbol input offers, by the names the graph panel's Pick list shows: level_events, the
// game's sounds and the level graphs' other symbols. Rebuilt with level_events or when the sound list arrives.
const ui::SymbolChoiceIndex& level_symbols(const ui::EditorController&);

// Must-fail switches for agent_script_tests.
inline bool g_mutant_events_unchecked   = false;   // an event port takes any hash
inline bool g_mutant_pattern_status_unloaded = false;   // add_pattern reports its status without the editor's ledger
inline bool g_mutant_pattern_family_from_spec = false;  // add_pattern takes ModeSpec's family ("social" on a stock level)
inline bool g_mutant_add_pattern_ungated = false;       // add_pattern inserts without the server gate (ruling 2)
inline bool g_mutant_no_graph_verdicts  = false;   // ec_edit drops the per-graph compile verdicts
inline bool g_mutant_graph_store_direct = false;   // graph ops write the GraphStore instead of submitting a command
inline bool g_mutant_unchecked_connect  = false;   // connect_data appends the wire without the editor's checks
inline bool g_mutant_graph_check_drops_warnings = false;   // the graph_check read leaves out the Check's warnings
inline bool g_mutant_comment_at_origin = false;            // graph.add_comment ignores the Comment button's placement
inline bool g_mutant_ops5_comment_adapter_off = false;     // graph comments are not entities: find, set_fields and delete miss them
inline bool g_mutant_ops6_node_adapter_off = false;        // graph nodes are not entities: set_fields cannot move them
inline bool g_mutant_ops6_clip_keys_append_drops = false;  // set_fields' {"append":[...]} on a clip curve's keys adds nothing
inline bool g_mutant_ops6_node_copy_off = false;           // create's copy_of does not take graph node ids
inline bool g_mutant_ops6_make_clip_off = false;        // set_fields' Clip true leaves the step an ordinary step
inline bool g_mutant_ops6_not_a_clip_keeps = false;     // set_fields' Clip false keeps the clip
inline bool g_mutant_ops6_animate_off = false;          // set_fields' "Animate <port>" true adds no curve
inline bool g_mutant_ops6_plays_off = false;            // a Play Timeline's Plays and Skip on fast-forward writes change nothing
// The `as` binding a spec-form node takes: graphs entry `entry`, spec key `key` (letters, digits, _).
std::string spec_binding(std::size_t entry, std::string_view key);

inline bool g_mutant_spec_keeps_dropped  = false;   // the spec form keeps a node whose key it dropped
inline bool g_mutant_events_skip_graphs  = false;   // the event rows leave out the authored graphs
// A node's timeline clip as read:script shows it and graph.set_clip takes it: times in whole microseconds, a key's
// in_frame / out_frame only where they differ from its frame.
mcp::Json clip_json(const script::NodeClip&);
// The reverse. A missing in_value / out_value is the key's value (an eased key), a missing handle frame its frame,
// length_us the end, fps 30, lo / hi the keys' frame span. nullopt with `why` set when `v` is not a clip.
std::optional<script::NodeClip> clip_from_json(const mcp::Json& v, std::string& why);

inline bool g_mutant_open_unverified    = false;   // open_stock ignores the verdict
inline bool g_mutant_palette_intrinsics = false;   // the palette drops the editor's flow intrinsics
inline bool g_mutant_verdict_hides_unchecked = false;   // the compile verdict's proof omits the unchecked nodes

// ec_edit proof:"summary": a verdict's proof keeps its tier and gains counts, but lists only the nodes the edit added
// or changed against `before` (the graph as the batch found it; null for a graph the batch made), plus node 0.
mcp::Json summarize_proof(const mcp::Json& proof, const script::AuthoredGraph* before, const script::AuthoredGraph& after);

}  // namespace echo::agent
