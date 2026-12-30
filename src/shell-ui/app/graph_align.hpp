#pragma once
// Align, straighten and moving a wire's end: pure edits on the authored graph, shared by the Graph panel, the
// assistant's graph.auto_layout {mode} and w7_nav_tests. Header-only because both the editor (app/*.cpp) and echo_agent
// (app/agent/*.cpp) call it, and app/*.cpp links into the editor alone.
#include <echo/scripting/graph_commands.hpp>
#include <echo/scripting/graph_layout.hpp>

#include <algorithm>
#include <cfloat>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace echo::shell {

enum class AlignMode : u8 { Left, Right, Top, Bottom, Straighten };

struct AlignModeName {
    AlignMode        mode;
    std::string_view id;      // graph.auto_layout's `mode`
    std::string_view label;   // the node menu's item, also the undo entry
};
inline constexpr AlignModeName kAlignModes[] = {
    {AlignMode::Left, "left", "Align left"},       {AlignMode::Right, "right", "Align right"},
    {AlignMode::Top, "top", "Align top"},          {AlignMode::Bottom, "bottom", "Align bottom"},
    {AlignMode::Straighten, "straighten", "Straighten"},
};

inline std::optional<AlignMode> align_mode(std::string_view id) {
    for (const AlignModeName& m : kAlignModes)
        if (m.id == id) return m.mode;
    return std::nullopt;
}

inline std::string_view align_label(AlignMode mode) {
    for (const AlignModeName& m : kAlignModes)
        if (m.mode == mode) return m.label;
    return {};
}

// The node boxes as the canvas measured them, in node order. The Graph panel installs it so the assistant aligns right
// and bottom edges by what is drawn; without a panel (tests) node_extent's estimate stands in.
using CanvasExtents = std::vector<script::NodeExtent> (*)(const script::AuthoredGraph&);
// w7_nav_tests' must-fail lever: graph.auto_layout {mode} submits its moves as two undo entries.
inline bool g_mutant_align_two_undo = false;
inline CanvasExtents g_canvas_extents = nullptr;

inline std::vector<script::NodeExtent> canvas_extents(const script::AuthoredGraph& g, const script::NodeCatalog* catalog) {
    return g_canvas_extents != nullptr ? g_canvas_extents(g) : script::node_extents(g, catalog);
}

// The listed nodes moved in one edit. Left / Top line their left / top edges up with the outermost of them, Right /
// Bottom their right / bottom edges (by `extents`, in node order). Straighten puts each node level with the listed node on
// its left that runs it (a flow wire in) or, without one, feeds its first wired input; a node with neither keeps its row. Ids
// the graph lacks are skipped; with fewer than two nodes left the graph comes back unchanged.
inline script::AuthoredGraph align_nodes(const script::AuthoredGraph& g, std::span<const u32> ids, AlignMode mode,
                                         std::span<const script::NodeExtent> extents) {
    script::AuthoredGraph out = g;
    std::unordered_map<u32, std::size_t> index;
    index.reserve(g.nodes.size());
    for (std::size_t i = 0; i < g.nodes.size(); ++i) index.emplace(g.nodes[i].id, i);
    std::unordered_map<u32, std::size_t> picked;
    for (const u32 id : ids)
        if (const auto it = index.find(id); it != index.end()) picked.emplace(id, it->second);
    if (picked.size() < 2) return out;

    const auto extent = [&](std::size_t i) { return i < extents.size() ? extents[i] : script::NodeExtent{}; };
    if (mode == AlignMode::Straighten) {
        // only a feeder on the left counts: a loop's wire back must not move the head of its chain
        const auto leads = [&](u32 from, u32 to) {
            const auto f = picked.find(from), t = picked.find(to);
            return f != picked.end() && t != picked.end() && g.nodes[f->second].x < g.nodes[t->second].x;
        };
        std::unordered_map<u32, u32> feeder;
        for (const script::ExecLink& l : g.links)
            if (leads(l.from, l.to)) feeder.try_emplace(l.to, l.from);
        for (const script::DataLink& d : g.data)
            if (leads(d.from, d.to)) feeder.try_emplace(d.to, d.from);
        std::vector<std::size_t> order;
        order.reserve(picked.size());
        for (const auto& [id, i] : picked) order.push_back(i);
        // left to right, so a chain settles from its head
        std::sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) {
            return g.nodes[a].x != g.nodes[b].x ? g.nodes[a].x < g.nodes[b].x : g.nodes[a].id < g.nodes[b].id;
        });
        for (const std::size_t i : order) {
            if (const auto f = feeder.find(g.nodes[i].id); f != feeder.end()) out.nodes[i].y = out.nodes[picked.at(f->second)].y;
        }
        return out;
    }
    float edge = mode == AlignMode::Left || mode == AlignMode::Top ? FLT_MAX : -FLT_MAX;
    for (const auto& [id, i] : picked) {
        const script::GraphNode& n = g.nodes[i];
        switch (mode) {
        case AlignMode::Left: edge = std::min(edge, n.x); break;
        case AlignMode::Top: edge = std::min(edge, n.y); break;
        case AlignMode::Right: edge = std::max(edge, n.x + extent(i).w); break;
        case AlignMode::Bottom: edge = std::max(edge, n.y + extent(i).h); break;
        case AlignMode::Straighten: break;
        }
    }
    for (const auto& [id, i] : picked) {
        script::GraphNode& n = out.nodes[i];
        switch (mode) {
        case AlignMode::Left: n.x = edge; break;
        case AlignMode::Top: n.y = edge; break;
        case AlignMode::Right: n.x = edge - extent(i).w; break;
        case AlignMode::Bottom: n.y = edge - extent(i).h; break;
        case AlignMode::Straighten: break;
        }
    }
    return out;
}

}  // namespace echo::shell

namespace echo::ui {
class EditorController;
}
namespace echo::agent {
// Graph `name` with `nodes` aligned (align_nodes, sized by canvas_extents), submitted to the controller as ONE undo
// entry: the node menu's Align items and graph.auto_layout {mode} both run it. Defined in agent/ops_graph_layout.cpp;
// `moved` is false when nothing changed.
Status submit_align(ui::EditorController&, const std::shared_ptr<script::GraphStore>&, const std::string& name, std::span<const u32> nodes,
                    shell::AlignMode, bool& moved);
}  // namespace echo::agent

namespace echo::shell {

// One end of a wire: a flow arrow (in, or an exit by its ordinal) or a value dot (by port name).
struct WireEnd {
    enum class Kind : u8 { ExecIn, ExecOut, DataIn, DataOut };
    Kind        kind{};
    u32         node{};
    u32         exit{};
    std::string port;
};

// Every wire at `from` moved so that it ends at `to` instead, each keeping its other end, as one edit: an input's wire to
// another input, an output's wires to another output. Refused with connect's own sentence when a wire cannot end at `to`
// (a value type that does not fit, a loop), and in plain words when the ends differ in side or kind or `from` has no wire.
inline script::Edit move_wire_ends(const script::AuthoredGraph& g, const script::NodeCatalog& cat, const WireEnd& from, const WireEnd& to) {
    using Kind = WireEnd::Kind;
    const auto refused = [](std::string why) {
        script::Edit e;
        e.refusal = std::move(why);
        return e;
    };
    if (from.kind != to.kind) {
        return refused(from.kind == Kind::ExecIn || from.kind == Kind::ExecOut || to.kind == Kind::ExecIn || to.kind == Kind::ExecOut
                           ? "A flow arrow's wire moves to another flow arrow, a value dot's to another value dot."
                           : "Drop the wire's end on a pin of the same side: an input on an input, an output on an output.");
    }
    if (from.node == to.node && from.exit == to.exit && from.port == to.port) return refused("The wire already ends here.");
    script::Edit out{g, {}};
    const auto then = [&](script::Edit next) {
        if (!next.graph) {
            out = std::move(next);
            return false;
        }
        out = std::move(next);
        return true;
    };
    std::size_t moved = 0;
    switch (from.kind) {
    case Kind::DataIn: {
        const auto wire = std::find_if(g.data.begin(), g.data.end(), [&](const script::DataLink& d) { return d.to == from.node && d.in_port == from.port; });
        const auto read = std::find_if(g.reads.begin(), g.reads.end(), [&](const script::VariableRead& r) { return r.node == from.node && r.port == from.port; });
        if (wire == g.data.end() && read == g.reads.end()) break;
        if (wire == g.data.end() && !read->component.empty()) {
            return refused("This input reads one number of " + read->variable + "; unlink it and drop " + read->variable + " on the other input.");
        }
        const script::DataLink was = wire != g.data.end() ? *wire : script::DataLink{};
        const std::string variable = wire == g.data.end() ? read->variable : std::string();
        if (!then(script::disconnect_port(*out.graph, from.node, from.port))) return out;
        if (!then(variable.empty() ? script::connect_data(*out.graph, cat, was.from, was.out_port, to.node, to.port)
                                   : script::connect_variable(*out.graph, cat, variable, to.node, to.port)))
            return out;
        moved = 1;
        break;
    }
    case Kind::DataOut:
        for (const script::DataLink& d : g.data) {
            if (d.from != from.node || d.out_port != from.port) continue;
            // connect_data replaces what fed the input, so the old wire goes with it
            if (!then(script::connect_data(*out.graph, cat, to.node, to.port, d.to, d.in_port))) return out;
            ++moved;
        }
        break;
    case Kind::ExecOut: {
        std::vector<u32> targets;
        for (const script::ExecLink& l : g.links)
            if (l.from == from.node && l.exit == from.exit) targets.push_back(l.to);
        if (targets.empty()) break;
        if (!then(script::disconnect_exec(*out.graph, from.node, from.exit))) return out;
        for (const u32 target : targets) {
            if (!then(script::connect_exec(*out.graph, cat, to.node, to.exit, target))) return out;
            ++moved;
        }
        break;
    }
    case Kind::ExecIn:
        for (const script::ExecLink& l : g.links) {
            if (l.to != from.node) continue;
            if (!then(script::disconnect_exec(*out.graph, l.from, l.exit))) return out;
            if (!then(script::connect_exec(*out.graph, cat, l.from, l.exit, to.node))) return out;
            ++moved;
        }
        break;
    }
    if (moved == 0) return refused("This pin has no wire to move.");
    return out;
}

}  // namespace echo::shell
