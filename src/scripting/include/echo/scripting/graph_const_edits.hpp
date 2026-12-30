#pragma once
// A stock script's value edits (Document::script_const_edits patch the PC module) made on the graph lifted from the
// same script, for a platform whose module is built from the graph.
#include <echo/scripting/graph_commands.hpp>

#include <span>
#include <string>
#include <vector>

namespace echo::script {

struct GraphConstEdits {
    AuthoredGraph            graph;
    std::vector<std::string> missing;   // the port of each edit the graph has no plain value for; not applied
};
GraphConstEdits apply_const_edits(AuthoredGraph lifted, std::span<const model::ScriptConstEdit>);

}  // namespace echo::script
