#pragma once

#include <optional>
#include <span>
#include <string_view>

#include <echo/bakes/rest_colour.hpp>

// The colour space of one SetInstanceModelColor node, from the script's own data first.
namespace echo::bakes {

// A colour node as a script graph holds it: `colorspace` is the node's own port value when the graph states one.
struct ScriptColourNode {
    u64                node{};
    std::optional<u32> colorspace;
};

enum class ScriptColourSpaceFrom : u8 { Graph, StockTable, Unknown };

struct ScriptColourSpaceRead {
    std::optional<ScriptColourSpace> space;   // empty when Unknown: the value is then shown and kept as stored
    ScriptColourSpaceFrom            from{ScriptColourSpaceFrom::Unknown};
};

// The node's own port when its graph is at hand (an authored or imported graph carries it), else the stock
// table's row for a stock script's node. A node neither names is Unknown: no space is assumed for it.
inline ScriptColourSpaceRead script_node_colour_space_read(u64 script_asset, u64 node, std::span<const ScriptColourNode> graph) noexcept {
    for (const ScriptColourNode& n : graph)
        if (n.node == node && n.colorspace)
            return {*n.colorspace == 0 ? ScriptColourSpace::Linear : ScriptColourSpace::Gamma, ScriptColourSpaceFrom::Graph};
    if (const std::optional<ScriptColourSpace> stock = script_node_colour_space(script_asset, node)) return {stock, ScriptColourSpaceFrom::StockTable};
    return {};
}

// What a colour row says about where its colour space came from.
inline std::string_view script_colour_space_text(const ScriptColourSpaceRead& read) noexcept {
    if (!read.space) return "colour space not known: the value is shown as stored";
    const bool linear = *read.space == ScriptColourSpace::Linear;
    if (read.from == ScriptColourSpaceFrom::Graph) return linear ? "linear, as this script's node says" : "sRGB, as this script's node says";
    return linear ? "linear, as the stock script's node says" : "sRGB, as the stock script's node says";
}

}  // namespace echo::bakes
