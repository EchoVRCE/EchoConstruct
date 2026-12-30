#pragma once
// F14 P14-1 (D-SPLIT): who runs what in multiplayer. Each thread of an authored graph split into the effects only the
// host runs (behind a stock server test) and the effects every headset runs, plus the NET.GRAPH.* findings.
// UI-free: the mode checks and the Gamemode page's "Who runs where" table call this.
#include <echo/scripting/graph_commands.hpp>
#include <echo_contracts.hpp>
#include <ui/gamemode_checks.hpp>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace echo::ui::net {

enum Effect : u16 { kAuthority = 1, kScreen = 2, kMove = 4, kSound = 8, kVarWrite = 16, kVarRead = 32, kShow = 64 };   // kShow: light, material, animation, effect

// Gating is decided PER EFFECT NODE, never per thread (R3). An effect node is "gated" when every exec path from the
// thread root to it passes the server exit of a stock server test (gamemode::server_exit_map, the forms
// requests_gated lists); otherwise it is "ungated" and runs on every machine.
// One per Set Variable node, and per variable a node reads; feeds_screen: the reading node writes a screen.
struct VarUse  { u64 name{}; bool gated{}; bool feeds_screen{}; std::size_t slot{}; };   // slot: the node's index
// TransformSet* / Teleport / PhysicsSet*Velocity nodes. The graph's Actor literal holds the object's ActorId while the
// level is open (its nodeid only on disk), so the target is that id; `literal` is false when the target is wired in,
// external or unset, and then it is not checked.
struct MoveUse { ActorId target{}; bool gated{}; bool literal{}; };
struct FlowUse { std::size_t slot{}; bool gated{}; };   // a node the thread runs: its index in the graph's nodes
struct ThreadSplit {
    u32                  entry{};
    std::size_t          entry_slot{};    // index of the entry in the graph's nodes
    std::string          entry_title;
    u16                  host_effects{};    // OR of the Effect bits of the GATED effect nodes reachable from entry
    u16                  every_effects{};   // OR of the Effect bits of the UNGATED effect nodes reachable from entry
    std::vector<VarUse>  writes, reads;
    std::vector<MoveUse> moves;
    std::vector<FlowUse> flow;            // in node order
    bool                 press_entry{};     // On Event on an event_roles.tsv event named for a button, press or zone
};

// One per thread root (no incoming exec link), in node order. A thread may set bits in both masks: OnStart ->
// SetText2Node -> Branch(isserver) exit 0 -> SendEventGlobal(request) gives every_effects = kScreen, host_effects =
// kAuthority. Authority = authority_sends. O(N+E) for the graph, plus each thread's own nodes and edges.
std::vector<ThreadSplit> thread_split(const script::AuthoredGraph&, std::string_view family, std::string_view roles_tsv);

// "requests, screen, moves" for a mask; "nothing" for 0.
std::string effect_names(u16 effects);

struct NetFinding { std::string code; std::string message; std::string graph; u32 node{}; };

// Over all threads of one graph. Variables are per graph per machine: the engine replicates values only through the
// separate CR15NetVar component (on the stock rules actors next to CScript, kits_members.tsv; graphs read it with
// R15NetVarNameExpression and listen with onnetvarchanged), never through a script's own variables.
// NET.GRAPH.UNSYNCED_READ (Warning): every write of variable v is gated and an ungated read of v sits in a thread
//   whose every_effects has kScreen and feeds that screen write; or every write is ungated and a gated read sits in a thread whose host_effects has
//   kAuthority. A variable written both ways is ambiguous and not reported.
// NET.GRAPH.DISPLAY_HOST_ONLY (Warning): a thread whose host_effects has kScreen.
// NET.GRAPH.MOVE_EVERY_MACHINE (Warning): an ungated literal move whose target is a networked physics object.
// NET.GRAPH.PRESS_HOST_ONLY (Info): press_entry, host_effects != 0 and no kScreen in every_effects.
// Those four give the thread's entry as `node`; the six below give the node itself. All six only warn, skip a
// target, event or value that is wired in, and speak once per graph and object, event or value.
// NET.GRAPH.SHOW_HOST_ONLY (Warning), once per thread: a gated step that shows or plays something (screens and moves have
//   their own), or switches an object players can see. No message carries it, and of the stock scripts' 9,600 such steps
//   none but debug prints and one canvas stands behind the server test.
// NET.GRAPH.MOVE_HOST_ONLY (Warning): a gated literal move of an object that is not networked physics.
// NET.GRAPH.EVENT_HOST_ONLY (Warning): an event only ever sent by gated local sends, when a graph here shows, plays or
//   moves something ungated on it. Events in event_roles.tsv are the rules' own and are skipped.
// NET.GRAPH.CLIENT_WRITE (Warning): an On Event named for a button, press or touch leads to an ungated R15NetSet* of
//   a shared value, and the thread sends nothing over the network. `localvars` on means the value is not shared.
//   Zones are left out: the host may run a zone's event too, and then the value does change.
// NET.GRAPH.RANDOM_EVERYWHERE (Warning): an ungated Random Delay leads to an ungated move, show or variable write.
// NET.GRAPH.NO_RECEIVER (Warning), once per node: an R15NetSendEvent whose `peer` is empty. None of the stock scripts' is.
// NET.GRAPH.LATE_JOIN (Info): only an event sent with R15NetSendEvent, or for a mover a round event of the game's, moves or
//   switches an object, and its graph reads no shared value, so a player who joins later never gets the change.
// O(N+E) per thread.
std::vector<NetFinding> graph_net_findings(std::span<const gamemode::HostGraph>, const model::Document&, std::string_view family,
                                           std::string_view roles_tsv);
Severity finding_severity(std::string_view code) noexcept;

namespace detail {
enum class SplitMutant : u8 { None, IgnoreGate, PerThread, NodeIds };
void set_split_mutant(SplitMutant) noexcept;
}  // namespace detail

}  // namespace echo::ui::net
