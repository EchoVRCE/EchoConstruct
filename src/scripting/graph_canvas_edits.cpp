// The Graph canvas's editor-only edits: reroutes on wires, and copy and paste of a selection.
#include <algorithm>
#include <cfloat>
#include <set>
#include <unordered_map>
#include <unordered_set>

#include <echo/scripting/graph_commands.hpp>

namespace echo::script {
namespace {

CanvasEditMutant g_mutant = CanvasEditMutant::None;

Edit refused(std::string why) { return {std::nullopt, std::move(why)}; }

bool same_wire(const GraphReroute& a, const GraphReroute& b) {
    return a.from == b.from && a.to == b.to && a.exit == b.exit && a.in_port == b.in_port;
}

void drop_wire(AuthoredGraph& g, const GraphReroute& r) {
    if (r.in_port.empty()) {
        std::erase_if(g.links, [&](const ExecLink& l) { return l.from == r.from && l.exit == r.exit && l.to == r.to; });
    } else {
        std::erase_if(g.data, [&](const DataLink& l) { return l.from == r.from && l.to == r.to && l.in_port == r.in_port; });
    }
}

}  // namespace

void set_canvas_edit_mutant(CanvasEditMutant m) { g_mutant = m; }

bool reroute_wire_exists(const AuthoredGraph& g, const GraphReroute& r) {
    if (r.in_port.empty()) {
        return std::any_of(g.links.begin(), g.links.end(),
                           [&](const ExecLink& l) { return l.from == r.from && l.exit == r.exit && l.to == r.to; });
    }
    return std::any_of(g.data.begin(), g.data.end(),
                       [&](const DataLink& l) { return l.from == r.from && l.to == r.to && l.in_port == r.in_port; });
}

Edit add_reroute(const AuthoredGraph& g, GraphReroute r, std::size_t before) {
    if (!reroute_wire_exists(g, r)) return refused("That wire no longer exists.");
    AuthoredGraph out = g;
    r.id = out.next_id();
    auto at = out.reroutes.end();
    std::size_t seen = 0;
    for (auto it = out.reroutes.begin(); it != out.reroutes.end(); ++it) {
        if (same_wire(*it, r) && seen++ == before) {
            at = it;
            break;
        }
    }
    if (g_mutant == CanvasEditMutant::RerouteDropsWire) drop_wire(out, r);
    out.reroutes.insert(at, std::move(r));
    return {std::move(out), {}};
}

AuthoredGraph copy_nodes(const AuthoredGraph& g, std::span<const u32> ids) {
    std::unordered_set<u32> picked;
    for (const u32 id : ids) {
        const GraphNode* n = g.node(id);
        const bool comment = std::any_of(g.comments.begin(), g.comments.end(), [&](const GraphComment& c) { return c.id == id; });
        if (n != nullptr ? !n->raw : comment) picked.insert(id);
    }
    const auto in = [&](u32 id) { return picked.contains(id); };
    AuthoredGraph clip;
    std::set<std::string_view> variables;
    for (const GraphNode& n : g.nodes) {
        if (!in(n.id)) continue;
        GraphNode copy = n;
        copy.listener.reset();   // it names a stock save counter of this graph, which the copy does not carry
        if (!copy.variable.empty()) variables.insert(n.variable);
        clip.nodes.push_back(std::move(copy));
    }
    for (const GraphComment& c : g.comments) {
        if (in(c.id)) clip.comments.push_back(c);
    }
    for (const ExecLink& l : g.links) {
        if (in(l.from) && in(l.to)) clip.links.push_back(l);
    }
    for (const PlayLink& p : g.plays) {
        if (in(p.from) && in(p.to)) clip.plays.push_back(p);
    }
    for (const DataLink& l : g.data) {
        if (in(l.from) && in(l.to)) clip.data.push_back(l);
    }
    for (const VariableRead& r : g.reads) {
        if (!in(r.node)) continue;
        clip.reads.push_back(r);
        variables.insert(r.variable);
    }
    for (const GraphReroute& r : g.reroutes) {
        if (in(r.from) && in(r.to) && reroute_wire_exists(g, r)) clip.reroutes.push_back(r);
    }
    for (const GraphVariable& v : g.variables) {
        if (variables.contains(v.name)) clip.variables.push_back(v);
    }
    return clip;
}

Edit paste_nodes(const AuthoredGraph& g, const AuthoredGraph& clip, float x, float y, std::vector<u32>* added) {
    if (clip.nodes.empty() && clip.comments.empty()) return refused("There are no nodes to paste.");
    if (std::any_of(clip.nodes.begin(), clip.nodes.end(), [](const GraphNode& n) { return n.raw.has_value(); })) {
        return refused("Stock-kept nodes cannot be pasted: their ids are the game's own.");
    }
    AuthoredGraph out = g;
    // A copied variable the game knows by the same key as one here (one of them renamed) is that variable.
    std::unordered_map<std::string, std::string> same_variable;
    for (const GraphVariable& v : clip.variables) {
        const auto have = std::find_if(out.variables.begin(), out.variables.end(), [&](const GraphVariable& o) { return o.name == v.name; });
        if (have != out.variables.end()) {
            if (have->kind != v.kind) return refused("This graph already has a variable named " + v.name + " of another type. Rename one first.");
            continue;
        }
        if (const GraphVariable* kept = other_variable_keyed(out, variable_key(v), v.name)) {
            if (kept->kind != v.kind) {
                return refused("The copied variable " + v.name + " is this graph's " + kept->name + " under another name, but of another type. Rename one first.");
            }
            same_variable.emplace(v.name, kept->name);
            continue;
        }
        out.variables.push_back(v);
    }
    const auto own_name = [&](std::string& variable) {
        if (const auto it = same_variable.find(variable); it != same_variable.end()) variable = it->second;
    };
    float left = FLT_MAX, top = FLT_MAX;
    for (const GraphNode& n : clip.nodes) {
        left = std::min(left, n.x);
        top = std::min(top, n.y);
    }
    for (const GraphComment& c : clip.comments) {
        left = std::min(left, c.x);
        top = std::min(top, c.y);
    }
    const float dx = x - left, dy = y - top;

    std::unordered_map<u32, u32> id_of;
    u32 next = out.next_id();
    if (added != nullptr) added->clear();
    const auto fresh = [&](u32 old) {
        id_of.emplace(old, next);
        if (added != nullptr) added->push_back(next);
        return next++;
    };
    for (GraphNode n : clip.nodes) {
        own_name(n.variable);
        n.id = fresh(n.id);
        n.x += dx;
        n.y += dy;
        out.nodes.push_back(std::move(n));
    }
    for (GraphComment c : clip.comments) {
        c.id = fresh(c.id);
        c.x += dx;
        c.y += dy;
        out.comments.push_back(std::move(c));
    }
    // A clipboard from elsewhere may name nodes it does not hold; those wires are left out.
    const auto both = [&](u32& from, u32& to) {
        const auto a = id_of.find(from), b = id_of.find(to);
        if (a == id_of.end() || b == id_of.end()) return false;
        from = a->second;
        to = b->second;
        return true;
    };
    if (g_mutant != CanvasEditMutant::PasteDropsWires) {
        for (ExecLink l : clip.links) {
            if (both(l.from, l.to)) out.links.push_back(l);
        }
        for (PlayLink p : clip.plays) {
            if (both(p.from, p.to)) out.plays.push_back(p);
        }
        for (DataLink l : clip.data) {
            if (both(l.from, l.to)) out.data.push_back(std::move(l));
        }
    }
    for (VariableRead r : clip.reads) {
        if (const auto it = id_of.find(r.node); it != id_of.end()) {
            r.node = it->second;
            own_name(r.variable);
            out.reads.push_back(std::move(r));
        }
    }
    for (GraphReroute r : clip.reroutes) {
        if (!both(r.from, r.to)) continue;
        r.id = next++;
        r.x += dx;
        r.y += dy;
        if (reroute_wire_exists(out, r)) out.reroutes.push_back(std::move(r));
    }
    return {std::move(out), {}};
}

}  // namespace echo::script
