#include <echo/scripting/graph_commands.hpp>

#include <algorithm>
#include <utility>

namespace echo::script {
namespace {

Edit refuse(std::string why) { return {std::nullopt, std::move(why)}; }

GraphNode* raw_node(AuthoredGraph& g, u32 id) {
    const auto it = std::find_if(g.nodes.begin(), g.nodes.end(), [&](const GraphNode& n) { return n.id == id; });
    return it != g.nodes.end() && it->raw ? &*it : nullptr;
}

}  // namespace

Edit set_raw_literal(const AuthoredGraph& g, u32 node, std::size_t literal, u64 bits) {
    AuthoredGraph out = g;
    GraphNode* n = raw_node(out, node);
    if (n == nullptr) return refuse("Only a stock node keeps its values this way.");
    if (literal >= n->raw->literals.size()) return refuse("This stock node has no such value.");
    auto& value = n->raw->literals[literal].value;
    if (value.is_rdata) return refuse("This value is a text constant stored with the stock script; it cannot be edited here.");
    value.bits = bits;
    return {std::move(out), {}};
}

Edit replace_raw_expression(const AuthoredGraph& g, u32 node, std::size_t expression, u64 bits) {
    AuthoredGraph out = g;
    GraphNode* n = raw_node(out, node);
    if (n == nullptr) return refuse("Only a stock node has computed inputs.");
    auto& roots = n->raw->expr_roots;
    if (expression >= roots.size()) return refuse("This stock node has no such computed input.");
    auto dst = roots[expression].dst;
    auto& literals = n->raw->literals;
    if (std::any_of(literals.begin(), literals.end(), [&](const auto& l) { return l.dst == dst; })) {
        return refuse("This input already has a value.");
    }
    roots.erase(roots.begin() + static_cast<std::ptrdiff_t>(expression));
    literals.push_back({std::move(dst), {false, bits}});
    return {std::move(out), {}};
}

}  // namespace echo::script
