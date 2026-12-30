#pragma once
// The objects a script names in its steps and object lists.
#include <algorithm>
#include <iterator>
#include <string_view>
#include <unordered_set>

#include <echo/scripting/graph_commands.hpp>

namespace echo::ui {

// Calls `visit` with the bits of every object link; a link the game resolves by itself, or to nothing, is left out.
template <class Graph, class Visit>
void visit_object_links(Graph& graph, Visit visit) {
    const auto see = [&](auto& literal) {
        const bool names_one = literal.type == script::PinType::Actor && !literal.external && !literal.game_none;
        if (names_one && literal.bits != 0 && literal.bits != script::kMissingActor) visit(literal.bits);
    };
    for (auto& node : graph.nodes) {
        for (auto& [port, literal] : node.literals) see(literal);
    }
    for (auto& set : graph.target_sets) {
        for (auto& row : set.rows) see(row.actor);
    }
}

// A step that moves an object, or lets players through it while it is open.
inline bool is_moving_step(const script::GraphNode& node) { return node.type == "EnablePlatformNode" || node.type == "EnableCollisionNode"; }

// Whether the script does nothing but move objects: the script of a path or a slide, which sits on the level's script
// object. One with any other kind of step, or that moves an object it doesn't name, does more than that.
inline bool is_mover_script(const script::AuthoredGraph& graph) {
    static constexpr std::string_view kSteps[] = {"OnEvent", "Branch", "GetVariable", "SetVariable", "GreaterNumber", "DelayNode", "EnablePlatformNode", "EnableCollisionNode",
                                                  // a repeating path's wait for the match's clock
                                                  "R15NetServerTimeModExpression", "LessOrEqualNumber", "And", "SubtractNumbers",
                                                  // a door's: its wait, and the count of who is near with the flag it shares
                                                  "AddIntegers", "EqualInteger", "OnStart", "GreaterInteger", "AddNumbers", "R15NetGameExpression", "R15NetFlag", "R15NetSetFlag",
                                                  // its state as the server has it, for players who join later
                                                  "WaitUntil", "Not"};
    const auto names_its_object = [](const script::GraphNode& node) {
        const auto object = node.literals.find("actor");
        return object != node.literals.end() && object->second.bits != 0 && !object->second.game_none && !object->second.external;
    };
    return graph.target_sets.empty() && std::ranges::any_of(graph.nodes, [](const auto& node) { return node.type == "EnablePlatformNode"; })
        && std::ranges::all_of(graph.nodes, [&](const auto& node) {
               return std::ranges::find(kSteps, node.type) != std::end(kSteps) && (!is_moving_step(node) || names_its_object(node));
           });
}

// Whether the script only moves these objects, and no other.
inline bool only_moves(const script::AuthoredGraph& graph, const std::unordered_set<u64>& objects) {
    if (!is_mover_script(graph)) return false;
    bool named = false, others = false;
    visit_object_links(graph, [&](u64 id) { (objects.contains(id) ? named : others) = true; });
    return named && !others;
}

// Many game steps take their object as a symbol, its nodeid ("How many players are in a zone": actor; "Is a player in a zone": volume).
inline bool symbol_names_object(std::string_view port, script::PinType type) noexcept {
    const bool zone = port == "volume" || (port.starts_with("addvolumes_") && port.ends_with("_value"));
    return type == script::PinType::Symbol && (zone || port.ends_with("actor") || port.ends_with("actorname") || port == "nodeid");
}

// "Player", the game's name for the player at this PC or headset. No map holds an object with it.
inline constexpr u64 kLocalPlayer = 0x41d2d7311b3a020cULL;

// Turns those symbols into object links, for a graph whose links hold nodeids.
inline void link_object_symbols(script::AuthoredGraph& graph) {
    for (auto& node : graph.nodes) {
        for (auto& [port, literal] : node.literals) {
            if (literal.bits != kLocalPlayer && symbol_names_object(port, literal.type)) literal.type = script::PinType::Actor;
        }
    }
}

}  // namespace echo::ui
