#include <echo/scripting/graph_heals.hpp>

#include <algorithm>
#include <set>

#include <echo/scripting/graph.hpp>

namespace echo::script {
namespace {

constexpr std::string_view kUnknownVariable = "SCR.GRAPH.UNKNOWN_VARIABLE";
constexpr std::string_view kLoopNoWait      = "SCR.GRAPH.EXEC_LOOP_NO_WAIT";
constexpr std::string_view kWaitType        = "WaitAFrameNode";

std::string g_mutant;

std::string quoted_name(const AuthoredGraph& g, const NodeCatalog& c, u32 id) {
    const GraphNode*    n = g.node(id);
    const NodeTypeInfo* e = n != nullptr ? c.find(n->type) : nullptr;
    if (e != nullptr && !e->friendly.empty()) return "'" + e->friendly + "'";
    return n != nullptr ? "'" + n->type + "'" : "a node that is gone";
}

bool declares(const AuthoredGraph& g, std::string_view variable) {
    return std::ranges::any_of(g.variables, [&](const GraphVariable& v) { return v.name == variable; });
}

std::string_view axes_of(VarKind k) {
    switch (k) {
        case VarKind::Real2: return "xy";
        case VarKind::Real3: return "xyz";
        case VarKind::Real4: return "xyzw";
        default:             return {};
    }
}

struct KindWords {
    VarKind          kind;
    std::string_view word;
    std::string_view start;
};
// Tried in this order: the plainest kind every read of the variable accepts.
constexpr KindWords kKinds[] = {
    {VarKind::Real, "number", "0"},
    {VarKind::Int, "whole number", "0"},
    {VarKind::Bool, "true/false", "false"},
    {VarKind::Actor, "object", "no object"},
    {VarKind::String, "text", "empty text"},
    {VarKind::Real2, "two-number", "0 on both axes"},
    {VarKind::Real3, "three-number", "0 on every axis"},
    {VarKind::Real4, "four-number", "0 on every axis"},
};

// A read into a port the node no longer has constrains nothing: the check names that port on its own.
bool every_read_accepts(const AuthoredGraph& g, const NodeCatalog& c, std::string_view variable, VarKind kind) {
    return std::ranges::all_of(g.reads, [&](const VariableRead& r) {
        if (r.variable != variable) return true;
        if (!r.component.empty()) return r.component.size() == 1 && axes_of(kind).find(r.component[0]) != std::string_view::npos;
        const std::vector<CatalogPort> ports = node_ports(g, c, r.node);
        const auto port = std::ranges::find_if(ports, [&](const CatalogPort& p) { return !p.output && p.name == r.port; });
        return port == ports.end() || pin_type_accepts(port->type, kind);
    });
}

const KindWords* kind_every_read_accepts(const AuthoredGraph& g, const NodeCatalog& c, std::string_view variable) {
    for (const KindWords& k : kKinds) {
        if (var_kind_authorable_per_instance(k.kind) && every_read_accepts(g, c, variable, k.kind)) return &k;
    }
    return nullptr;
}

std::optional<Heal> declare_read_variable(const AuthoredGraph& g, const NodeCatalog& c, u32 node) {
    for (const VariableRead& r : g.reads) {
        if (r.node != node || declares(g, r.variable)) continue;
        // A read left over from a rename: creating the old name would give the game two variables with one key.
        if (const GraphVariable* kept = other_variable_keyed(g, static_cast<u64>(rad_hash(r.variable)), r.variable)) {
            if (!every_read_accepts(g, c, r.variable, kept->kind)) return std::nullopt;
            AuthoredGraph out = g;
            for (VariableRead& read : out.reads) {
                if (read.variable == r.variable) read.variable = kept->name;
            }
            return Heal{std::move(out), quoted_name(g, c, node) + " read '" + r.variable + "', which was renamed to '" + kept->name +
                                            "'. It now reads '" + kept->name + "'."};
        }
        const KindWords* k = kind_every_read_accepts(g, c, r.variable);
        if (k == nullptr) return std::nullopt;
        Edit made = add_variable(g, r.variable, k->kind);
        if (!made.graph) return std::nullopt;
        return Heal{std::move(*made.graph), "Created the " + std::string(k->word) + " variable '" + r.variable + "', which " +
                                                quoted_name(g, c, node) + " reads. It starts at " + std::string(k->start) +
                                                "; change that in the Variables list."};
    }
    return std::nullopt;
}

bool ends_the_frame(const AuthoredGraph& g, u32 id) {
    const GraphNode* n = g.node(id);
    return n != nullptr && std::ranges::find(kLatentNodeTypes, n->type) != std::end(kLatentNodeTypes);
}

// The link that closes a same-frame loop through `node`: it runs into `node` from a node `node` reaches without
// passing a Delay or a Wait A Frame.
const ExecLink* closing_link(const AuthoredGraph& g, u32 node) {
    std::set<u32>    reached{node};
    std::vector<u32> open{node};
    while (!open.empty()) {
        const u32 at = open.back();
        open.pop_back();
        if (ends_the_frame(g, at)) continue;
        for (const ExecLink& l : g.links) {
            if (l.from == at && reached.insert(l.to).second) open.push_back(l.to);
        }
    }
    const auto it = std::ranges::find_if(g.links, [&](const ExecLink& l) {
        return l.to == node && reached.contains(l.from) && !ends_the_frame(g, l.from);
    });
    return it == g.links.end() ? nullptr : &*it;
}

std::optional<Heal> wait_in_loop(const AuthoredGraph& g, const NodeCatalog& c, u32 node) {
    const NodeTypeInfo* wait = c.find(kWaitType);
    const ExecLink*     closing = closing_link(g, node);
    if (wait == nullptr || closing == nullptr) return std::nullopt;
    const ExecLink   link = *closing;
    const GraphNode* from = g.node(link.from);
    const GraphNode* to = g.node(link.to);
    if (from == nullptr || to == nullptr) return std::nullopt;

    Edit placed = add_node(g, c, kWaitType, (from->x + to->x) * 0.5f, std::max(from->y, to->y) + 120.f);
    if (!placed.graph) return std::nullopt;
    const auto added = std::ranges::find_if(placed.graph->nodes, [&](const GraphNode& n) { return g.node(n.id) == nullptr; });
    if (added == placed.graph->nodes.end()) return std::nullopt;
    const u32                       wait_id = added->id;
    const std::vector<CatalogExit>& exits = node_exits(*added, *wait);
    if (exits.empty()) return std::nullopt;
    const u32 wait_exit = exits.front().ordinal;

    Edit into = connect_exec(*placed.graph, c, link.from, link.exit, wait_id);
    if (!into.graph) return std::nullopt;
    Edit out = connect_exec(*into.graph, c, wait_id, wait_exit, link.to);
    if (!out.graph) return std::nullopt;
    return Heal{std::move(*out.graph), "Put a " + wait->friendly + " between " + quoted_name(g, c, link.from) + " and " +
                                           quoted_name(g, c, link.to) + ", so the loop runs once a frame instead of hanging the game."};
}

}  // namespace

void set_heal_mutant(std::string_view name) { g_mutant = std::string(name); }
std::string_view heal_mutant() noexcept { return g_mutant; }

bool carries_stock_script(const AuthoredGraph& g) {
    return g.entry_order.has_value() || !g.raw_edges.empty() || !g.raw_functions.empty() || !g.raw_variables.empty() ||
           !g.literal_pool.empty() || !g.save_counters.empty() || !g.node_traces.empty() ||
           std::ranges::any_of(g.nodes, [](const GraphNode& n) { return n.raw.has_value() || n.lifted_id.has_value(); });
}

bool heals(std::string_view code) noexcept { return code == kUnknownVariable || code == kLoopNoWait; }

std::optional<Heal> heal(const AuthoredGraph& g, const NodeCatalog& c, const GraphRefusal& refusal) {
    if (carries_stock_script(g) && g_mutant != "heal-touches-stock") return std::nullopt;
    if (refusal.code == kUnknownVariable) return declare_read_variable(g, c, refusal.node);
    if (refusal.code == kLoopNoWait) return wait_in_loop(g, c, refusal.node);
    return std::nullopt;
}

std::optional<HealedGraph> heal_all(const AuthoredGraph& g, const NodeCatalog& c, const model::Document& doc, std::string_view code) {
    HealedGraph       out{g, {}, {}};
    // Each heal removes at least one undeclared read or one loop, so this bounds the work on any graph.
    const std::size_t most = g.reads.size() + g.links.size() + 1;
    for (std::size_t i = 0; i < most; ++i) {
        const std::vector<GraphRefusal> found = unsupported_constructs(out.graph, c, doc);
        std::optional<Heal>             healed;
        for (const GraphRefusal& r : found) {
            if (r.code == code && (healed = heal(out.graph, c, r))) break;
        }
        if (!healed) break;
        out.graph = std::move(healed->graph);
        out.did.push_back(std::move(healed->did));
        out.steps.push_back(out.graph);
    }
    if (out.did.empty()) return std::nullopt;
    return out;
}

std::vector<std::string> graphs_on_no_object(const GraphStore& store, const std::set<std::string>& attached) {
    std::vector<std::string> out;
    if (g_mutant == "attach-not-raised") return out;
    for (std::string& name : store.names()) {
        if (attached.contains(name)) continue;
        const std::shared_ptr<const AuthoredGraph> graph = store.get(name);
        if (graph != nullptr && !graph->nodes.empty()) out.push_back(std::move(name));
    }
    return out;
}

}  // namespace echo::script
