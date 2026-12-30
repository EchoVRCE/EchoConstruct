#pragma once
// Heals for the script checks a rule can fix (W7-HEAL): a read of a variable the graph never declared gets the
// variable; an exec loop that would hang the game gets a Wait A Frame on the link that closes it.
// Pure functions over one graph. The editor applies them as one undo step and reports `did` (app/script_fixes.cpp).
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include <echo/scripting/graph_commands.hpp>

namespace echo::script {

// A graph lifted from one of the game's own scripts, edited since or not. A heal never touches one: what it carries
// from the game is not the editor's to rewrite on its own.
bool carries_stock_script(const AuthoredGraph&);

bool heals(std::string_view refusal_code) noexcept;

struct Heal {
    AuthoredGraph graph;
    std::string   did;   // one plain sentence for the user, naming the nodes by their friendly names
};
// The graph with `refusal` healed. nullopt: the code has no heal, the graph carries a stock script, or the graph
// no longer has what the refusal names.
std::optional<Heal> heal(const AuthoredGraph&, const NodeCatalog&, const GraphRefusal& refusal);

struct HealedGraph {
    AuthoredGraph            graph;
    std::vector<std::string> did;         // one sentence per heal, in the order applied
    std::vector<AuthoredGraph> steps;     // the graph after each heal; steps.back() == graph
};
// Heals every refusal of `code` that unsupported_constructs reports, re-checking after each. nullopt when none
// could be healed.
std::optional<HealedGraph> heal_all(const AuthoredGraph&, const NodeCatalog&, const model::Document&, std::string_view code);

// Stored graphs with steps that no object of the level runs, given the names of the attached ones. The game never
// loads such a script; the editor says so and offers to attach it.
std::vector<std::string> graphs_on_no_object(const GraphStore&, const std::set<std::string>& attached);

// w7_heal_tests must-fails: "heal-touches-stock" drops the stock guard; "heal-two-undo" makes the editor submit each
// heal as its own undo step; "attach-not-raised" reports no graph as running nowhere.
void             set_heal_mutant(std::string_view name);
std::string_view heal_mutant() noexcept;

}  // namespace echo::script
