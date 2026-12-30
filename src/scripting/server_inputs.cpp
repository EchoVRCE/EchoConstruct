#include <echo/scripting/server_inputs.hpp>

#include <algorithm>

namespace echo::script {
namespace {

bool is_value(const NodeCatalog& c, const GraphNode& n) {
    const NodeTypeInfo* e = c.find(n.type);
    return e != nullptr && (e->is_expression || e->role == NodeRole::Operator || e->role == NodeRole::GetVariable);
}

}  // namespace

const ServerInput* server_input(std::string_view node_type, std::string_view port) {
    const auto it = std::ranges::find_if(kServerInputs, [&](const ServerInput& in) { return in.node == node_type && in.port == port; });
    return it == std::end(kServerInputs) ? nullptr : &*it;
}

std::string server_input_note(const ServerInput& in) {
    return std::string("Works on Echo-RS servers only.") + (in.tried ? "" : "\nNot yet tried in the real game.");
}

std::optional<AuthoredGraph> without_server_inputs(const AuthoredGraph& g, const NodeCatalog& c) {
    std::vector<std::pair<u32, std::string_view>> inputs;
    for (const GraphNode& n : g.nodes) {
        for (const ServerInput& in : kServerInputs) {
            if (n.type == in.node) inputs.emplace_back(n.id, in.port);
        }
    }
    if (inputs.empty()) return std::nullopt;
    // the input itself, or a setting of it such as "userid.fparam"
    const auto dropped = [&](u32 node, std::string_view port) {
        return std::ranges::any_of(inputs, [&](const auto& in) {
            return in.first == node && port.starts_with(in.second) && (port.size() == in.second.size() || port[in.second.size()] == '.');
        });
    };

    AuthoredGraph    out = g;
    std::vector<u32> sources;
    std::size_t      removed = 0;
    for (const auto& input : inputs) {
        removed += std::erase_if(out.node(input.first)->literals, [&](const auto& l) { return dropped(input.first, l.first); });
    }
    removed += std::erase_if(out.reads, [&](const VariableRead& r) { return dropped(r.node, r.port); });
    removed += std::erase_if(out.data, [&](const DataLink& l) {
        if (!dropped(l.to, l.in_port)) return false;
        sources.push_back(l.from);
        return true;
    });
    if (removed == 0) return std::nullopt;
    std::erase_if(out.operator_orders, [&](const GraphOperatorOrder& o) { return dropped(o.node, o.port); });

    std::vector<u32> unused;
    while (!sources.empty()) {
        const u32 id = sources.back();
        sources.pop_back();
        const GraphNode* n = out.node(id);
        if (n == nullptr || !is_value(c, *n) || std::ranges::any_of(out.data, [&](const DataLink& l) { return l.from == id; })) continue;
        unused.push_back(id);
        std::erase_if(out.data, [&](const DataLink& l) {
            if (l.to != id) return false;
            sources.push_back(l.from);
            return true;
        });
    }
    if (unused.empty()) return out;
    return remove_nodes(out, unused).graph;
}

}  // namespace echo::script
