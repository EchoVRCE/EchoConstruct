#pragma once

#include <string_view>
#include <vector>

#include <echo/scripting/graph_commands.hpp>
#include <echo/assembler/script_stage.hpp>
#include <echo/scripting/event_registry.hpp>

namespace echo::ui {

// The graph panel's Check, which the graph_check read also runs: the construct refusals and warnings, then (with
// `codegen`) the compile's blocking diagnostics, and the proof ledger's gaps once the graph compiles. `codegen` off is
// the per-edit check: it compiles only to find proof gaps, and keeps no compile diagnostics.
struct GraphCheck {
    std::vector<script::GraphRefusal> issues, warnings;
    std::vector<ScriptProofGap>       gaps;   // ordered by node
    bool                              proof_known{};
};
GraphCheck check_graph(const script::AuthoredGraph&, const script::NodeCatalog&, const model::Document&, std::string_view graph_name,
                       const script::EventRegistry* events, bool codegen = true);

// What to say when a script that can't be exported yet is attached to an object. Empty: nothing is missing.
std::string attached_but_incomplete(const script::AuthoredGraph&, const script::NodeCatalog&, const model::Document&);

// The note the panel's Comment button adds; graph.add_comment's defaults.
struct CommentBox {
    float x{0}, y{-120}, w{320}, h{200};
};
inline constexpr std::string_view kNewCommentText = "Comment";

}  // namespace echo::ui
