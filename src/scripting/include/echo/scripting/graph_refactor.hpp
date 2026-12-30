#pragma once
// Variable refactors over an authored graph. Each returns one Edit, so each is one undo entry.

#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <echo/scripting/graph_commands.hpp>

namespace echo::script {

// The variable nodes a kind can be bound to, as add_variable and set_node_variable themselves answer.
struct VariableNodes {
    bool get{}, set{};
};
VariableNodes variable_nodes(const NodeCatalog&, VarKind);
// The kinds a new variable is offered in: every kind add_variable takes that a Get or a Set node can use.
std::span<const VarKind> offered_variable_kinds(const NodeCatalog&);
std::string_view         variable_kind_label(VarKind) noexcept;

// One place a variable is used: a Get or Set Variable node (`port` empty), or an input that reads it.
struct VariableUse {
    u32         node{};
    std::string port;
    friend bool operator==(const VariableUse&, const VariableUse&) = default;
};
std::vector<VariableUse> variable_uses(const AuthoredGraph&, std::string_view name);

// Renames a variable and every use of it. The key the module and a level's rows bind it by stays the same.
Edit rename_variable(const AuthoredGraph&, std::string_view from, std::string_view to);
// A Get (or Set) Variable node at (x, y), bound to `variable`. Its id is the graph's next_id() before the edit.
Edit add_variable_node(const AuthoredGraph&, const NodeCatalog&, std::string_view variable, bool set, float x, float y);

// A variable's starting value as numbers: one for a number, an integer or a true/false (0 or 1), one per lane for
// a vector. nullopt: the kind starts with something else (a text, an object, a symbol).
std::optional<std::vector<double>> variable_numbers(const GraphVariable&);
Edit set_variable_numbers(const AuthoredGraph&, std::string_view name, std::span<const double> numbers);

// Turns a data wire into a variable: a new Set Variable stores the wire's value on the way into the node the wire
// fed, and that node's input reads the variable. The variable's kind is the one the two ports agree on.
Edit promote_wire_to_variable(const AuthoredGraph&, const NodeCatalog&, u32 from, std::string_view out_port, u32 to,
                              std::string_view in_port, std::string_view name);

// Must-fail switches for w7_vars_tests.
inline bool g_mutant_rename_misses_use = false;   // rename leaves the inputs that read the variable on the old name
inline bool g_mutant_drop_unbound      = false;   // add_variable_node places the node without its variable
inline bool g_mutant_promote_unspliced = false;   // the promoted wire's Set Variable is left out of the flow

}
