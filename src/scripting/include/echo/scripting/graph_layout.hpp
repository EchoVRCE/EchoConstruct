#pragma once
#include <echo/scripting/graph_commands.hpp>

#include <cstddef>
#include <span>
#include <unordered_map>
#include <vector>

namespace echo::script {

// A node's box on the canvas. The layout spaces nodes by it, so it must not come out smaller than what the
// Graph panel draws: node_extent is the one estimate the layout and the panel's node drawing share, and a
// size the canvas measured wins over it (LayoutOptions::measured).
struct NodeExtent {
    float w{}, h{};
};
NodeExtent node_extent(const AuthoredGraph&, const NodeCatalog*, const GraphNode&);
// Every node's extent, in node order; one pass over the graph where node_extent makes one per call.
std::vector<NodeExtent> node_extents(const AuthoredGraph&, const NodeCatalog*);

struct LayoutOptions {
    const NodeCatalog*                         catalog = nullptr;    // null: roles and sizes read from the graph alone
    const std::unordered_map<u32, NodeExtent>* measured = nullptr;   // canvas sizes by node id, where drawn
    // Non-empty: arrange only these nodes, keeping their bounding box's top-left; every other node and comment stays.
    std::span<const u32> only;
    bool collapse_large_lanes = false;   // a new lane frame over 40 nodes starts collapsed (an import's table of contents)
    // false skips crossing reduction (the depth-first first order, the sweeps and the swaps) and leaves each layer
    // in node id order: graph_layout_tests' must-fail lever.
    bool reduce_crossings = true;
};

// Blueprint layout. Each entry (On Start, On Initialize, each On Event, each function) heads a lane of the exec
// nodes it reaches first; lanes stack top to bottom in the graph's entry order, each framed by a comment titled
// with the entry's name. Inside a lane, exec flow runs left to right in layers (longest path, cycles cut at their
// back edge), each layer ordered by barycentre sweeps and adjacent swaps to cut wire crossings, and placed with
// real node sizes so nothing overlaps and an exit-0 chain stays on one line. A value-only node sits left of the
// first node it feeds, its own inputs further left. Positions and lane frames are the only things that change.
AuthoredGraph auto_layout(const AuthoredGraph&, const LayoutOptions& = {});

// True when two nodes sit on the same spot, as they do in a graph imported without positions.
bool needs_layout(const AuthoredGraph&);

// Wire pairs that cross, each wire a straight segment between its pins as node_extent places them.
std::size_t wire_crossings(const AuthoredGraph&, const NodeCatalog*);
// Node pairs whose node_extent boxes overlap.
std::size_t node_overlaps(const AuthoredGraph&, const NodeCatalog*);

// W4-ROUTE: readable wires. Routes are view state: the panel draws them, the document never holds them.
struct Vec2 {
    float x{}, y{};
    friend bool operator==(const Vec2&, const Vec2&) = default;
};

struct WirePath {
    u32               from_node{}, to_node{};   // node ids
    u16               from_pin{}, to_pin{};     // an exec wire: the exit (or plays slot) and 0; a data wire: the pin rows
    std::vector<Vec2> points;                   // the polyline from the output pin to the input pin, reroutes included
    bool              back_edge{};              // runs right to left: drawn below its lane
};

struct RouteOptions {
    const NodeCatalog* catalog = nullptr;   // pin rows as the layout reads them; null: from the graph alone
    bool avoid_boxes = true;   // false: every piece is one straight pin-to-pin segment (graph_route_tests' must-fail lever)
};

// Every wire of the graph routed around the node boxes, as `extents` (in node order; a zero or missing entry takes
// node_extent's estimate) and the node positions place them. A forward wire spanning several columns runs through the
// gaps between them and never through a box; a back edge (layout's cycle cut, or a self-loop) leaves its exit, drops
// below the lowest box of its lane and re-enters from the left. The graph's reroutes are fixed waypoints. Pure and
// deterministic; O(E * L log N) for L columns crossed.
std::vector<WirePath> route_wires(const AuthoredGraph&, std::span<const NodeExtent> extents, const RouteOptions& = {});

// The geometry route_wires works on, for a canvas that measures its own boxes and pins.
inline constexpr u32 kAnyLane = ~u32{0};
inline constexpr u32 kNoRouteBox = ~u32{0};
struct RouteBox {
    float x0{}, y0{}, x1{}, y1{};
    u32   lane = kAnyLane;   // the frame a back edge stays inside; kAnyLane: the whole graph
};
struct RouteRequest {
    Vec2 from, to;   // leaves `from` rightwards, enters `to` from the left
    u32  from_box = kNoRouteBox, to_box = kNoRouteBox;   // the boxes the ends sit on; kNoRouteBox for a reroute
};
struct RoutedPiece {
    std::vector<Vec2> points;
    bool              back_edge{};
};
std::vector<RoutedPiece> route_pieces(std::span<const RouteBox>, std::span<const RouteRequest>, const RouteOptions& = {});

}  // namespace echo::script
