#pragma once
#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include <imgui.h>

#include <echo/scripting/graph_commands.hpp>
#include <echo/scripting/graph_layout.hpp>
#include <echo/scripting/graph_starters.hpp>
#include <echo/scripting/node_palette.hpp>
#include <ui/map_builder.hpp>

#include "shell.hpp"

namespace echo::shell {

// The level's script graphs compiled for the map being exported, over a snapshot of the graphs taken
// now: the play job runs it on its worker while the author keeps editing.
ui::ScriptProvider graph_scripts_for_export(Shell&);

// The Graph panel's background build of the current graph (the panel's "Build:" line).
enum class PrebuildState { Idle, Waiting, Building, Ready, Failed };

// What the Graph panel showed on its last frame, for the script UX selftest.
struct GraphPanelView {
    std::string              current;
    std::string              attach_sentence;
    PrebuildState            build{PrebuildState::Idle};
    std::string              build_text;
    std::vector<std::string> issues;
    std::size_t              presses_pending{};
    std::string              flash;   // the panel's last one-line message (a starter's refusal or warnings)
};
GraphPanelView graph_panel_view();

// appended (W2-F9a): SC8's starter library as the graph panel loads it; nullptr with `error` set when absent.
const script::StarterLibrary* graph_starter_library(std::string* error = nullptr);
// Reads My patterns again into that library, after Save as my pattern (the panel's or the agent's graph.save_pattern).
void reload_my_patterns();
void graph_panel_show(const std::string& name);
// The panel's per-graph view state, never saved in the graph: kept by the graph_view entity (agent/graph_view_entity.cpp),
// which the assistant reads with find / describe and sets with set_fields. Off for a graph never set.
bool graph_view_hide_unwired(std::string_view graph);
void set_graph_view_hide_unwired(std::string_view graph, bool on);
// Opens `graph` in the Graph panel and, when `node` is not 0, selects and frames that node once the canvas draws it.
void graph_panel_focus(const std::string& graph, u32 node);
std::pair<std::string, u32> graph_panel_focus_target();   // the last focus asked for (selftests)
// S3 P4: the Node Library's Add: puts `type` at the middle of the open graph's view on the panel's next draw.
void graph_panel_add_type(std::string type);
// Any packet's "add this to the graph" (FWR-23): `type` with `fields` set on its ports, at the middle of the open graph's
// view on the next draw, one undo step; a refused field adds nothing. The agent's twin is graph.add_node {type, lit}.
struct PresetField {
    std::string     port;
    script::Literal value;
};
void graph_panel_add_node(std::string type, std::vector<PresetField> fields);
// Queues the Node Library's pattern insert: the next draw adds it to the open graph at the view centre, one step.
void graph_panel_insert_pattern(std::string key, std::vector<script::StarterArg> args);
// The family the panel's starters, pattern inserts and attach sentence use: the insertion gate's
// (ui::gamemode::request_family), so arena, combat or social.
std::string graph_panel_gametype(Shell&);
// S1c: shows stock script `asset` in the Graph panel as the game ships it, with structural edits.
void graph_panel_open_stock(u64 asset);
void graph_panel_close_stock();
std::optional<u64> graph_panel_stock();   // the stock script shown, if any
// Draws the open stock script and returns true; false when none is open.
bool draw_stock_view(Shell&);

// Selftest probe of the Level scripts panel (--selftest-node-library).
struct StockScriptsCounters {
    int           frames{};               // panel bodies drawn while counting
    int           steady_frames{};        // of those, the ones whose model was current
    int           rows{};                 // list rows drawn, all frames
    std::uint64_t steady_allocations{};   // heap allocations in the steady frames' bodies
};

// Selftest probes for the Script workspace: what the chrome (Script toolbar, Graph details or the in-graph sidebar)
// and the canvas drew, and what the chrome allocated while counting.
namespace graph_probe {
struct Counters {
    int           toolbars{};         // Script toolbar draws
    int           details_bodies{};   // Graph details panel bodies
    int           sidebar_bodies{};   // in-graph sidebar bodies
    std::uint64_t chrome_allocations{};
    int           nodes_total{};      // the last canvas frame: nodes in the graph
    int           nodes_drawn{};      // the last canvas frame: node bodies submitted
    int           links_drawn{};
    int           watch_frames{};     // frames the watched node's body was drawn
    int           watch_visible{};    // frames the watched node lay inside the view
    int           stock_wires_total{};   // the last canvas frame: stock data wires the graph has
    int           stock_wires_drawn{};   // the last canvas frame: of those, the ones submitted
};
// Where a drawn node's pins sat, in canvas units: the rightmost input pin edge and the leftmost output pin edge.
struct PinSide {
    std::uint32_t node{};
    int           inputs{}, outputs{};
    float         in_right{-1e30f}, out_left{1e30f};
    float         left{}, right{};   // the node's own edges
};
struct FindView {
    std::size_t hits{};
    int         at{-1};   // the hit framed last; -1 before the first
};
// PopupOwnQuery: the Add popup builds its own query that hides Unavailable types (W5-NODES' must-fail).
enum class Mutant : std::uint8_t { None, DoubleSidebar, ChromeAllocates, NoCull, SkipBodies, AttachNoop,
                                   OneColumn, NoRawData, FindNoFrame, DuplicateNoop, PopupOwnQuery, AttachedUnranked };
void            count(bool on);   // clears the counters when turned on
const Counters& counters();
void            watch(u32 node);
const char*     attached_chip();   // "Attached to X" / "Not attached", as Graph details last showed it
void            set_mutant(Mutant);
void            draw_all(bool on);              // submit every node, culled or not
void            select(std::vector<u32> nodes); // selected on the next canvas draw
void            find(const std::string& query); // opens Find with `query`; the next draw finds its hits
FindView        find_view();
void            open_add(std::optional<script::DragPin> pin);   // opens the Add popup, as a wire dropped from `pin`
const std::vector<u32>& add_rows();                             // the palette rows the Add popup listed last
}  // namespace graph_probe

// GUX-01: the node types placed last on any graph, most recent first.
std::span<const std::string> node_recents();
// GR-12: the Graph panel's node body (its pins, colours and title) for a view that draws nodes the panel does not own,
// such as the stock script view. A pin is exec (flow triangle) or data (circle); the first exec input sits in the
// header, and so does a node's only exec output. Between that view's ed::Begin and ed::End.
enum class NodeDrawFlags : std::uint8_t { None, ReadOnly };
// Where each pin's wire ends, in canvas units, as last drawn.
struct PinPlaces {
    std::unordered_map<std::uint64_t, ImVec2> at;
    bool                                      moved = true;   // since the wires were last routed
    void note(std::uint64_t pin, ImVec2 place);
};
struct NodeViewPin {
    std::uint64_t    id{};          // 0: a line of text, no pin
    std::string_view label;
    bool             exec = true;
    bool             wired = false;
};
struct NodeView {
    std::uint64_t                id{};
    std::string_view             title;
    bool                         unknown = false;   // dimmed: a type this editor does not know
    std::span<const NodeViewPin> inputs, outputs;
    std::string_view             hint;              // the title's hover text on a read-only node; empty: the usual line
    std::string_view             game_name;         // what the game calls it, in the title's hover text
    PinPlaces*                   places{};          // set: where its pins are drawn goes here
    bool*                        all_exits{};       // set: a node with many exits shows the unused ones only while this is true
};
void draw_node_body(const NodeView&, NodeDrawFlags);

// A node with more exits than this shows the used ones and a "Show all" button. While a wire is dragged to it, it shows all.
inline constexpr std::size_t kManyExits = 8;

// Routes between the boxes; where wires from different exits run up or down the same gap, they lie side by side.
std::vector<std::vector<ImVec2>> routes_apart(std::span<const script::RouteBox>, std::span<const script::RouteRequest>);

// The node canvas in the shell's colours; ed's own link curves are unseen, RoutedWires draws them. After ed::SetCurrentEditor.
void style_node_canvas();

// Wires as routed lines above the canvas's background and under every node. ed keeps each link for its clicks, Delete
// and menus. A click on a line selects its link next frame, after ed has handled this frame's click as one on the background.
class RoutedWires {
public:
    void begin();
    void draw(std::uint64_t link, std::uint64_t from, std::uint64_t to, std::span<const ImVec2> route, const ImVec4& colour, float thickness);
    void end();
    std::uint64_t hovered() const { return hovered_; }   // the link under the mouse this frame, 0 for none

private:
    std::uint64_t hovered_{}, lit_{}, select_{};
    float         nearest_{};
    int           layer_{};
    bool          picking_{};
};

// True while the Graph panel has keyboard focus: its canvas copies, pastes, duplicates, deletes and frames its own nodes,
// so the level's commands on those keys stand aside.
bool graph_canvas_owns_edit_keys();

}  // namespace echo::shell
