#include <echo/scripting/contract_bridge.hpp>

#include <string>
#include <unordered_map>
#include <unordered_set>

namespace echo::script {

NarrowingCensus census_narrowing(const ScriptGraph& g) {
    NarrowingCensus c;
    c.nodes_total = static_cast<u32>(g.nodes.size());

    std::unordered_map<u32, u32> by_low;
    by_low.reserve(g.nodes.size() * 2);
    for (const NodeInstance& n : g.nodes) {
        if (n.id.slot() != 0) ++c.nodes_with_nonzero_slot;
        ++by_low[n.id.node_hash()];
    }
    for (const auto& kv : by_low) {
        if (kv.second > 1) c.nodes_colliding_under_u32 += kv.second;
    }

    std::unordered_set<u64> negative_targets;
    for (const ExecutionEdge& e : g.execution_edges) {
        if (e.to.slot() < 0) negative_targets.insert(e.to.raw);
    }
    c.targets_negative_as_i64 = static_cast<u32>(negative_targets.size());

    c.data_facts_unrepresentable =
        static_cast<u32>(g.data_edges.size() + g.variable_port_edges.size() +
                         g.variable_writes.size() + g.literal_bindings.size() +
                         g.derived_bindings.size() + g.expression_roots.size());
    return c;
}

Result<GraphIR> to_contract_ir(const ScriptGraph& g) {
    Result<GraphIR> out;

    const Status st = validate(g);
    if (!st.ok()) {
        for (const Diagnostic& d : st.diagnostics()) out.add(d);
        return out;
    }

    GraphIR ir;
    // ★ DESTRUCTURED so the copy cannot silently become partial. Every member of GraphIR is named
    //   here; add a field to that type and this function stops compiling until it is carried. The
    //   defect this guards against is the one `same_script` shipped for months -- a hand-maintained
    //   member list that stopped matching a growing struct.
    auto& [asset, nodes, transitions, variables, functions, attachments, data_edges,
           variable_port_edges, variable_writes, literal_bindings, derived_bindings,
           expression_roots, accessor_orders, literal_pool, while_count, for_count, thread_count,
           thread_data_count, save_counters] = ir;

    asset = g.asset;
    nodes = g.nodes;
    transitions = g.execution_edges;
    variables = g.variables;
    functions = g.functions;
    attachments = g.attachments;
    data_edges = g.data_edges;
    variable_port_edges = g.variable_port_edges;
    variable_writes = g.variable_writes;
    literal_bindings = g.literal_bindings;
    derived_bindings = g.derived_bindings;
    expression_roots = g.expression_roots;
    accessor_orders = g.accessor_orders;
    literal_pool = g.literal_pool;
    while_count = g.thread_sizing.while_count;
    for_count = g.thread_sizing.for_count;
    thread_count = g.thread_sizing.thread_count;
    thread_data_count = g.thread_sizing.thread_data_count;
    save_counters = g.save_counters;

    return Result<GraphIR>{std::move(ir)};
}

ScriptGraph from_contract_ir(const GraphIR& ir) {
    const auto& [asset, nodes, transitions, variables, functions, attachments, data_edges,
                 variable_port_edges, variable_writes, literal_bindings, derived_bindings,
                 expression_roots, accessor_orders, literal_pool, while_count, for_count, thread_count,
                 thread_data_count, save_counters] = ir;
    ScriptGraph g;
    g.asset = asset;
    g.nodes = nodes;
    g.execution_edges = transitions;
    g.variables = variables;
    g.functions = functions;
    g.attachments = attachments;
    g.data_edges = data_edges;
    g.variable_port_edges = variable_port_edges;
    g.variable_writes = variable_writes;
    g.literal_bindings = literal_bindings;
    g.derived_bindings = derived_bindings;
    g.expression_roots = expression_roots;
    g.accessor_orders = accessor_orders;
    g.literal_pool = literal_pool;
    g.thread_sizing = {while_count, for_count, thread_count, thread_data_count};
    g.save_counters = save_counters;
    return g;
}

}  // namespace echo::script
