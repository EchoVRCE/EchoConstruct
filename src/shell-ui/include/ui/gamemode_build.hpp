#pragma once
// F9 G3 (F9_FULL_DESIGN 4.3, 4.8.1): the mode graph. One graph from the ModeSpec: the starter, each part's pattern,
// then the stock server gate before every authority send (round end, score, win), as the stock arena rules gate
// their own (Branch on R15NetGameExpression.isserver, node 51d887ad). Build and Unbuild are one undo step each.
// UI-free: the template card, the Gamemode page, the checks and the MCP layer call this.
#include <echo/foundation/hex_key.hpp>
#include <echo/document-model/mode_spec.hpp>
#include <echo/scripting/published_values.hpp>
#include <echo/scripting/event_registry.hpp>
#include <echo/scripting/graph_commands.hpp>
#include <echo/scripting/graph_starters.hpp>
#include <echo/scripting/proof_ledger.hpp>
#include <echo_contracts.hpp>
#include <array>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace echo::ui {
class EditorController;
}

namespace echo::ui::gamemode {

struct GateSite { u32 entry{}; u32 branch{}; u32 expr{}; };   // node ids in the plan's graph

struct BuildPlan {
    std::string            graph_name;   // used only when a new graph is created (Identity)
    script::AuthoredGraph  graph;
    std::vector<GateSite>  gates;        // one per authority entry exit
    u64                    body_hash{};  // graph_body_hash(graph, doc)
    foundation::KeyText    values;       // mode_values()
    std::vector<std::string> waiting;    // labels of the parts left out until their screen is picked
};

// The authored body: nodes, exec links, data wires, literals, variables. Positions and comments are left out
// (moving a node is not an edit) and so is codegen. O(graph size). For a graph as the project file spells it.
u64 graph_body_hash(const script::AuthoredGraph&);
// The same for a graph of the open map `doc`: its objects have other ids each time the map is opened, so they are
// hashed as the file names them.
u64 graph_body_hash(const script::AuthoredGraph&, const model::Document& doc);

// data/scripts/event_roles.tsv beside the stock script tables, read once; empty when it cannot be read.
std::string_view event_roles_text();
// The family's end and win requests: event_roles.tsv `request` rows of that family whose role is round_end (N2).
std::vector<u64> end_requests(std::string_view event_roles_tsv, std::string_view family);
// starters.tsv and patterns.tsv, looked up as the Graph panel looks them up; nullptr (with `error`) when absent.
const script::StarterLibrary* mode_starter_library(std::string* error = nullptr);
// data/modes/published_values.tsv loaded once against the node catalogue and lift_census.tsv; empty when either is
// missing. Refused lines are left out (published_values_tests holds the shipped table to no refusal).
const std::vector<script::PublishedValue>& published_values_table();
// Reads the tables behind EditorController::mode_checks() that are read once and kept. Any thread.
void read_mode_tables();

// GM.BUILD.EMPTY (no template, no part) or GM.BUILD.SOCIAL; plan_mode_graph refuses with it before anything else.
std::optional<Diagnostic> build_refusal(const model::mode::ModeSpec&);
// Base = instantiate_starter(template_key) or an empty graph; insert_pattern per part; then server_gate over the
// whole graph. Refuses GM.BUILD.EMPTY, .SOCIAL, .CATALOG, .STARTER, .UNKNOWN, .ARG, .PATTERN and .MIXED (an authority
// entry that also reaches a display node, which the gate would hide on clients).
Result<BuildPlan> plan_mode_graph(const model::mode::ModeSpec&, const model::Document&, const script::StarterLibrary&,
                                  const script::NodeCatalog&);
Result<BuildPlan> plan_mode_graph(const model::mode::ModeSpec&, const model::Document&, const script::StarterLibrary&,
                                  const script::NodeCatalog&, std::string_view event_roles_tsv);

// For every OnStart / OnEvent exit whose exec-reachable set holds a Send Event Global of one of the family's
// `request` rows: an R15NetGameExpression and a Branch, isserver -> condition, the exit's successors moved behind
// Branch exit 0, exit 1 left unlinked (the thread ends), the entry linked to the Branch. Ids appended.
// Exits already behind a server test are left alone, so a second call adds nothing. `entries`, when given, limits
// the gate to those OnStart / OnEvent nodes.
std::vector<GateSite> server_gate(script::AuthoredGraph&, std::string_view family, std::string_view event_roles_tsv,
                                  const script::NodeCatalog&, std::span<const u32> entries = {});

// Ruling 2: the ONE helper every insertion path (New graph from starter, palette pattern insert, graph.add_pattern)
// runs on its edit before committing, so the gate lands in the same undo step. `inserted` limits the gate to the
// nodes just added (empty: the whole graph, as a starter is). Returns the gate's node ids. An empty
// event_roles_tsv reads event_roles_text().
std::vector<u32> gate_inserted_sends(script::Edit&, const script::NodeCatalog&, std::string_view family,
                                     std::span<const u32> inserted, std::string_view event_roles_tsv = {});

// The "add server gate" fix for MODE.NET.UNGATED on an authored graph: server_gate over the stored graph `name`, one
// undo step. Refuses GM.GATE.UNREACHED when a request starts somewhere the gate cannot reach.
Status gate_graph(EditorController&, script::GraphStore&, const script::NodeCatalog&, const std::string& name);

// The mixed-chain rule: an OnStart / OnEvent exit from which both a family request send and a display node (text,
// screen, UI page writer) are exec-reachable. The server gate on that exit would hide the display on every client,
// so plan_mode_graph refuses it (GM.BUILD.MIXED) and no shipped pattern or starter may have one. O(nodes + edges)
// per authority exit.
struct MixedChain { u32 entry{}; u32 display{}; };
std::optional<MixedChain> mixed_chain(const script::AuthoredGraph&, std::string_view family, std::string_view event_roles_tsv);

// C-CHECK's dominance check, owned here (ruling condition 1: G4 consumes it). True when no family request send is
// reachable from a thread root except through the server exit of a stock server test: a Branch on
// R15NetGameExpression.isserver (exit 0) or on EqualInteger(BoolToInteger(isserver), 0|1), R15NetIsServerNode or
// R15NetIsDedicatedNode (exit 0).
// Roots are nodes with no incoming exec link, so a function body counts as ungated. O(nodes + edges).
bool requests_gated(const script::AuthoredGraph&, std::string_view family, std::string_view event_roles_tsv);

// Family request sends (AUDITFIX's request_sends: every catalogue send that names an event, gamemode_build.cpp
// kSendPorts, carrying a request row) plus every node whose catalogue class is in kAuthorityNetWrites. requests_gated,
// server_gate (hence gate_inserted_sends and gate_graph) and mixed_chain all use it. O(N).
std::vector<u32> authority_sends(const script::AuthoredGraph&, std::string_view family, std::string_view event_roles_tsv);
// R4: an explicit allow-list of R15NETSET* classes, filled ONLY from step 0's evidence. A class is listed iff every
// stock instance of it is gated (behind a stock server test) in every stock asset that carries it. Classes found
// ungated anywhere in stock (expected: per-player ones such as R15NETSETENEMYTEAMMUTEDNODE, lobby ones such as
// R15NETSETLOADOUTNUMBERNODE, the SETLOBBYMEMBER*, INPERSONALSPACE, and any UI-script use) are NOT listed and are never
// authority. No prefix match: an unlisted R15NetSet* class is not authority.
// Empty: step 0 (19 classes over 50 lifted stock assets) found no class gated in every asset that carries it.
inline constexpr std::array<std::string_view, 0> kAuthorityNetWrites{};

// Requests stock sends ungated from a client-side script: every machine sends them and the mode host arbitrates, so
// they are not authority sends. Each row cites the stock asset that sends it. No score or round-end request is listed:
// those stay MODE.NET.UNGATED even where stock sends them ungated.
struct ClientRequest {
    std::string_view family;
    u64 hash;
    std::string_view name;
    std::string_view stock_asset;
};
inline constexpr ClientRequest kClientRequests[] = {
    {"arena", 0xdbc530bff86f1f05ull, "nevt_update_round_time", "fc4cbaae440e658c"},
};

// The authority sends a thread root reaches without passing a server exit, in id order: requests_gated is "none".
std::vector<u32> ungated_authority_sends(const script::AuthoredGraph&, std::string_view family, std::string_view event_roles_tsv);
// True when one of those is a networked-value write rather than a round request: MODE.NET.UNGATED's node kind.
bool ungated_net_write(const script::AuthoredGraph&, std::string_view family, std::string_view event_roles_tsv);
// Each stock server test in the graph (the forms requests_gated lists) mapped to the exit it runs on the server.
std::unordered_map<u32, u32> server_exit_map(const script::AuthoredGraph&);
// Text, screen and UI page writers: what a display part does on every machine (mixed_chain's display node).
bool is_display_node(const script::GraphNode&);

// ONE undo step: the target graph (Identity: rules_graph, else the first-slice card graph, else a new
// "<name>_mode") written, attached on the level's script host when it is not, and rules_graph, template_built,
// built_body_hash stamped. Refuses MODE.GRAPH.EDITED unless discard_edits. Refuses GM.BUILD.OWN_GRAPH when the Rules
// graph is the user's own (chosen on the Rules panel, never built) unless replace_own: then the built graph is a new
// one that becomes the Rules graph, and the own graph stays attached as a level graph, unchanged.
Status build_mode_graph(EditorController&, script::GraphStore&, const BuildPlan&, bool discard_edits, bool replace_own = false);
// The same step with the stored mode replaced by `next` and the rule edits by `rules` (a preset applied and built
// in one click). The target graph is still found from the current mode, so a rebuilt preset keeps its graph.
Status build_mode_graph(EditorController&, script::GraphStore&, const BuildPlan&, bool discard_edits,
                        model::mode::ModeSpec next, model::rules::Edits rules, std::string label, bool replace_own = false);
// ONE undo step: the mode graph detached, rules_graph, template_built and built_body_hash cleared. The graph stays
// in the store unless delete_graph and it is Current or Legacy.
Status unbuild_mode_graph(EditorController&, script::GraphStore&, bool delete_graph);
// The same step with the stored mode replaced by `next` and the rule edits by `rules` (a preset with no logic applied
// over a built mode, or Reset to Stock): the old graph stops running in the step that replaces the mode.
Status unbuild_mode_graph(EditorController&, script::GraphStore&, bool delete_graph, model::mode::ModeSpec next,
                          model::rules::Edits rules, std::string label);
// A graph's script asset is keyed by the map's name, so when the map is renamed (a stock copy saved under a new
// project name) every attached graph moves to the new map's key, and rules_graph with it, in ONE undo step.
// Nothing to move: no step.
Status follow_map_rename(EditorController&, const script::GraphStore&, const std::string& from, const std::string& to);
// Sets the Level name and moves the attached graphs to its keys, one undo step. Setting the name alone left them on
// the old key, which Save cannot see (it compares the name with itself) and the export refuses as SCR.STAGE.MAP_RENAMED.
Status rename_map(EditorController&, const std::string& name);
// The Play panel once keyed attached graphs by its own default name (the project's stem on a level the game does not
// ship, <level>_custom on a stock copy before its first save), which Save never moved. The autosave of a game
// level that was never saved holds them under the level's own name. On open, with no map name set, graphs left under
// those names move to the map's. Scripts a copied map or a template left under its former name (editors up to 25 December
// 2026) are linked again by the name their rows carry, with one Info; when two graphs share that name a Warning asks which.
// Nothing there: no step, nothing changes.
Status adopt_play_panel_map_keys(EditorController&);
// Editors up to 24 December 2026 stamped a mode with a screen so that the reopened map read as edited by hand. When the
// script is what the mode builds now, its stamp is set right: no undo step, nothing unsaved.
void restamp_unedited_mode(EditorController&);

// The level's events (SCRIPTING_V3 9) over the document and every stored graph, the stock event tables read once.
// Each event lists who sends it: a trigger volume, a button, a script. `project` names the events made in it.
script::EventRegistry mode_events(const model::Document&, const script::GraphStore*, std::string_view map,
                                  const script::EventRegistry* project = nullptr);
// An event as an agent or a fix names it: 0x<hash>, a name the map, the stock rules or the project already use,
// or a new name, minted on this map ("<map>/<name>") and kept with the project as the card's New... does.
struct NamedEvent {
    u64         hash{};
    std::string name;
};
Result<NamedEvent> name_event(EditorController&, std::string_view text);

enum class GraphState : u8 { NotBuilt, Current, Stale, Edited, Missing, Legacy, Orphan };
std::string_view graph_state_name(GraphState) noexcept;
// Attachment decides Missing, so the controller (document, map name, script host) is passed beside the frozen
// contract's arguments.
GraphState graph_state(const model::mode::ModeSpec&, const script::GraphStore*, const script::StarterLibrary&,
                       const EditorController&);
// Export and Play run this first, so a mode that is NotBuilt (with logic), Stale, Missing or Legacy is built in
// one undo step instead of blocking on MODE.GRAPH.STALE / MISSING / LEGACY. An Edited graph is left alone (a rebuild
// would discard the hand edits), and a plan or build refusal leaves the check to report it. Returns the Info line.
std::optional<std::string> build_mode_for_export(EditorController&, script::GraphStore&, const script::StarterLibrary&,
                                                 const script::NodeCatalog&);

// The store's graph whose asset is rules_graph under `map`.
std::optional<std::string> mode_graph_name(const model::mode::ModeSpec&, const script::GraphStore&, std::string_view map);

// The mode graph's proof per node (P10): tier, gaps by node id, and the warning sentence, generated with `doc`, the
// level the export compiles it against (the graph may bind the level's screens and triggers).
script::PatternStatus mode_graph_status(const script::AuthoredGraph&, const script::NodeCatalog&, const model::Document& doc,
                                        const script::ProofLedger&, const script::EventRegistry* project_events);

// The MODE.EXPORT.REPORT line a person reads, and the package's digest beside it as a key the two-player sheet
// spells (FWR-112 Q2 b). No digest when the package could not be read.
struct ModeReportLine {
    std::string                       text;
    std::optional<foundation::HexKey> package_digest;
};
ModeReportLine mode_report_line(const EditorController&, const std::filesystem::path& package);

namespace detail {
enum class BuildMutant : u8 { None, MapRenameKeepsKeys, SkipServerGate, SkipStarterGate, GateWrongExit, HashGeneratedCpp, NameIdentity, TwoUndoSteps, MixedChainAllowed, GateBothServerExits,
                               GlobalSendsOnly, InsertSkipsGate, BuildSkipsRecheck, NoRequestFallback,
                               AuthorityRequestsOnly, AuthorityNetsetPrefix, ClientRequestsOff, ClientRequestsAll,
                               StatusWithoutDocument, RenameAttachesTwice, SkipValueCap, DropValuePart, OverwriteOwn,
                               UnpickedScreenRefuses, ExportSkipsBuild, BareEventMintsAgain };
void set_build_mutant(BuildMutant) noexcept;
// Stands for a codegen change (HashGeneratedCpp's lever): only the mutant's hash reads it.
void set_codegen_salt_for_test(std::string salt);
// Must-fail lever for gamemode_page_tests: the mode checks get no event registry, so an event nothing sends is only
// the old warning.
void set_events_unchecked_for_test(bool) noexcept;
bool events_unchecked_for_test() noexcept;
}  // namespace detail

}  // namespace echo::ui::gamemode
