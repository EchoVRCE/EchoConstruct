#pragma once
// "Open as graph": a lifted stock script becomes an AuthoredGraph the Graph panel edits and the
// ordinary authored path (lower -> generate -> build) compiles. Nothing is carried from the stock
// module except what the graph itself states, so an unedited import compiles to a module whose
// differential against stock is 0 (mod_load --import-all), and an import that cannot say something
// the stock script does is refused node by node, never approximated.
//
// Identity is kept where the level depends on it: a node keeps the low half of its stock id (its
// slot is 0; lower() puts the exit stubs in slot 1 as stock does), and a variable keeps its stock
// name hash, which is what a CScriptCR row's per-row tables bind by.
#include <echo/scripting/graph_commands.hpp>

#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace echo::script {

namespace detail {
inline std::string g_import_mutant;   // must-fail lever: the named import rule claims its look-alike
}

struct ImportRefusal { u64 node; std::string code; std::string sentence; };
struct ImportResult  { AuthoredGraph graph; std::vector<ImportRefusal> refusals; };  // refusals non-empty => graph unusable

Result<ImportResult> import_stock_graph(const ScriptGraph& lifted, const NodeCatalog&, std::string_view graph_name);
// The same import for a stock script's graph, named by its asset id; nullopt refuses as an empty name does.
Result<ImportResult> import_stock_graph(const ScriptGraph& lifted, const NodeCatalog&, std::optional<u64> stock_graph);

// The layout imports had before auto_layout (graph_layout.hpp), kept as the crossing count the Blueprint layout
// is measured against: entries in column 0, each node one column right of the furthest exec predecessor, value
// nodes one column left of their first reader, every row a fixed 140 units. Deterministic.
AuthoredGraph layout_layers(AuthoredGraph);

// One line naming every refusal's code once, for the panel's greyed button and the harness.
std::string import_refusal_summary(std::span<const ImportRefusal>);

}  // namespace echo::script
