#include <algorithm>
#include <cctype>
#include <charconv>
#include <cmath>
#include <cstring>
#include <echo/document-model/mode_spec.hpp>
#include <echo/foundation/keys.hpp>
#include <ui/gamemode_build.hpp>
#include <ui/event_xref.hpp>
#include <ui/gated_insert.hpp>
#include <ui/graph_check.hpp>
#include <ui/gamemode_screen.hpp>
#include <ui/script_instances.hpp>
#include <ui/session.hpp>
#include "content.hpp"
#include "op_registry.hpp"
#include "row_source.hpp"
#include "script_graphs.hpp"
#include "graph_align.hpp"
#include "graph_files.hpp"
#include <ui/graph_pins.hpp>

#include <cmath>
#include <memory>
#include <vector>

namespace echo::agent {

Status submit_align(ui::EditorController& c, const std::shared_ptr<script::GraphStore>& store, const std::string& name,
                    std::span<const u32> nodes, shell::AlignMode mode, bool& moved) {
    moved = false;
    const auto graph = store ? store->get(name) : nullptr;
    if (!graph) return {};
    auto after = std::make_shared<const script::AuthoredGraph>(shell::align_nodes(*graph, nodes, mode, shell::canvas_extents(*graph, script_node_catalog())));
    if (*after == *graph) return {};
    const std::string label(shell::align_label(mode));
    if (shell::g_mutant_align_two_undo) {
        script::AuthoredGraph half = *graph;
        for (std::size_t i = 0; i < half.nodes.size(); ++i) {
            if (half.nodes[i].x == after->nodes[i].x && half.nodes[i].y == after->nodes[i].y) continue;
            half.nodes[i] = after->nodes[i];
            break;
        }
        auto first = std::make_shared<const script::AuthoredGraph>(std::move(half));
        if (Status s = c.submit_command(graph_edit_step(c, store, name, std::move(first), label, std::nullopt), label); !s.ok()) return s;
    }
    Status s = c.submit_command(graph_edit_step(c, store, name, std::move(after), label, std::nullopt), label);
    moved = s.ok();
    return s;
}

namespace {

Result<OpResult> run_auto_layout(OpContext& ctx, const Json& args) {
    const std::string& name = args["graph"].as_string();
    if (name.empty()) return failed("E_ARGS", "graph.auto_layout needs \"graph\"");
    const std::shared_ptr<script::GraphStore>& store = ctx.shell.session().graphs();
    if (!store) return failed("E_UNAVAILABLE", "No level is open");
    const auto graph = store->get(name);
    if (!graph) return failed("E_GRAPH_UNKNOWN", "No graph \"" + name + "\" is open; graph.open_stock opens a stock script first");
    std::vector<u32> only;
    if (const Json& nodes = args["nodes"]; !nodes.is_null()) {
        if (!nodes.is_array()) return failed("E_ARGS", "graph.auto_layout nodes is a list of node ids");
        for (const Json& v : nodes.items()) {
            const double id = v.is_number() ? v.as_number() : -1.0;
            if (id < 0 || id != std::floor(id) || id > 4294967295.0 || graph->node(static_cast<u32>(id)) == nullptr) {
                return failed("E_NODE_UNKNOWN", "Graph \"" + name + "\" has no node " + v.dump());
            }
            only.push_back(static_cast<u32>(id));
        }
    }
    std::optional<shell::AlignMode> mode;
    if (const Json& m = args["mode"]; !m.is_null()) {
        mode = m.is_string() ? shell::align_mode(m.as_string()) : std::nullopt;
        if (!mode) return failed("E_ARGS", "graph.auto_layout mode is one of left, right, top, bottom, straighten");
        if (only.size() < 2) return failed("E_ARGS", "graph.auto_layout with a mode lines up two or more nodes: list them in nodes");
    }
    OpResult res;
    if (mode) {
        bool moved = false;
        if (Status s = submit_align(ctx.shell, store, name, only, *mode, moved); !s.ok()) {
            return Result<OpResult>(std::vector<Diagnostic>(s.diagnostics().begin(), s.diagnostics().end()));
        }
        if (moved) res.changed.push_back("g:" + name);
        return res;
    }
    script::AuthoredGraph after = ui::arrange_like_canvas(*graph, script_node_catalog(), only);
    if (after == *graph) return res;
    const std::string label = only.size() >= 2 ? "Arrange selection" : "Auto-arrange";
    persist::AuthoredCommand authored{std::make_unique<script::GraphEditCommand>(store, name, graph, std::make_shared<const script::AuthoredGraph>(std::move(after)), label),
                                      persist::JournaledCommand{std::string(ui::kGraphEditKind), {}}};
    if (Status s = ctx.shell.submit_command(std::move(authored), label); !s.ok()) {
        return Result<OpResult>(std::vector<Diagnostic>(s.diagnostics().begin(), s.diagnostics().end()));
    }
    res.changed.push_back("g:" + name);
    return res;
}

const bool registered = [] {
    OpDef def;
    def.name = "graph.auto_layout";
    def.signature = "graph.auto_layout {graph, nodes?:[ids], mode?:left|right|top|bottom|straighten}";
    def.summary = "Arranges a graph as its Auto-arrange button does: given two or more nodes, only those move and every other "
                  "node stays; otherwise the whole graph. With a mode, the listed nodes line up as the node menu's Align "
                  "items do instead: left / right / top / bottom edges to the outermost, or straighten (each node level "
                  "with the listed node that runs or feeds it). One undo step.";
    def.examples = {R"({"op":"graph.auto_layout","graph":"g","nodes":[2,3,5]})",
                    R"({"op":"graph.auto_layout","graph":"g","nodes":[2,3,5],"mode":"left"})"};
    def.run = run_auto_layout;
    register_op(std::move(def));
    return true;
}();

}  // namespace
}  // namespace echo::agent
