#include <echo/scripting/graph_const_edits.hpp>

#include <echo/scripting/lift_facts.hpp>

#include <algorithm>
#include <optional>
#include <unordered_map>

namespace echo::script {
namespace {

// The literal bits for a constant patched as `bits`; nullopt for a type no value edit can hold.
std::optional<u64> literal_bits(PinType type, u64 bits) {
    switch (type) {
    case PinType::Int:  return static_cast<u64>(static_cast<i64>(static_cast<i32>(bits)));
    case PinType::Real: return bits & 0xffffffffu;
    case PinType::Bool: return (bits & 0xff) != 0 ? 1 : 0;
    case PinType::Symbol: return bits;
    default: return std::nullopt;
    }
}

bool apply_one(GraphNode& node, const model::ScriptConstEdit& edit) {
    if (node.raw) {
        const auto binding = std::ranges::find(node.raw->literals, edit.port, [](const LiteralBinding& b) -> const std::string& { return b.dst.port; });
        if (binding == node.raw->literals.end() || binding->value.is_rdata) return false;
        binding->value.bits = edit.new_bits;
        return true;
    }
    const auto literal = node.literals.find(edit.port);
    if (literal == node.literals.end()) return false;
    const std::optional<u64> bits = literal_bits(literal->second.type, edit.new_bits);
    if (!bits) return false;
    literal->second.bits = *bits;
    return true;
}

}  // namespace

GraphConstEdits apply_const_edits(AuthoredGraph lifted, std::span<const model::ScriptConstEdit> edits) {
    GraphConstEdits out{std::move(lifted), {}};
    std::unordered_map<u64, GraphNode*> by_id;
    for (GraphNode& n : out.graph.nodes) by_id.emplace(lowered_id(n).raw, &n);
    for (const model::ScriptConstEdit& edit : edits) {
        const std::optional<ParsedLocalName> name = parse_local_name(edit.node);
        const auto node = name ? by_id.find(name->node.raw) : by_id.end();
        if (node == by_id.end() || !apply_one(*node->second, edit)) out.missing.push_back(edit.port);
    }
    return out;
}

}  // namespace echo::script
