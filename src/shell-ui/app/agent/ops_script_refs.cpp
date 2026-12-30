#include <ui/script_refs.hpp>
#include <ui/session.hpp>

#include "op_registry.hpp"

#include <memory>
#include <string>
#include <vector>

namespace echo::agent {
namespace {

Json ref_json(const ui::ScriptRef& r) {
    Json row = Json::object();
    row.set("kind", std::string(ui::script_ref_kind_name(r.kind)));
    row.set("graph", r.graph);
    row.set("node", static_cast<u64>(r.node));
    row.set("title", r.title);
    row.set("host", r.host_label);
    row.set("stock", r.stock);
    row.set("detail", r.detail);
    return row;
}

Result<OpResult> run_refs(OpContext& ctx, const Json& args) {
    const std::shared_ptr<script::GraphStore>& store = ctx.shell.session().graphs();
    if (!store) return failed("E_UNAVAILABLE", "No level is open");
    const std::string& event = args["event"].as_string();
    const std::string& variable = args["variable"].as_string();
    const std::string& text = args["text"].as_string();
    const int asked = !event.empty() + !variable.empty() + !text.empty();
    if (asked != 1) return failed("E_ARGS", "script.refs takes one of \"event\", \"variable\" (with \"graph\") or \"text\"");
    const ui::ScriptRefIndex& index = ui::script_refs_cache().get(*store, ctx.shell.document(), ctx.shell.counters().publishes,
                                                                    ctx.shell.session().export_map_name());
    std::vector<ui::ScriptRef> rows;
    if (!event.empty()) {
        rows = index.refs_for_event(event);
    } else if (!variable.empty()) {
        const std::string& graph = args["graph"].as_string();
        if (graph.empty()) return failed("E_ARGS", "script.refs variable needs \"graph\", the graph that declares it");
        if (!store->get(graph)) return failed("E_GRAPH_UNKNOWN", "No graph \"" + graph + "\" is open");
        rows = index.refs_for_variable(graph, variable);
    } else {
        rows = index.search(text);
    }
    Json list = Json::array();
    for (const ui::ScriptRef& r : rows) list.push(ref_json(r));
    Json out = Json::object();
    out.set("refs", std::move(list));
    OpResult res;
    res.value_json = out.dump();
    return res;
}

const bool registered = [] {
    OpDef def;
    def.name = "script.refs";
    def.signature = "script.refs {event} | {graph, variable} | {text}";
    def.summary = "Find references across every script graph of the level, as the Script page's Find references and Search scripts "
                  "list them: an event's senders and listeners (with stock components and shipped scripts marked stock), a variable's "
                  "uses, or the nodes whose title, event or text holds `text`. Each row {kind, graph, node, title, host, stock, detail}; "
                  "`host` names the object the graph runs on. Changes nothing.";
    def.schema_json = R"({"type":"object","properties":{"event":{"type":"string"},"graph":{"type":"string"},"variable":{"type":"string"},"text":{"type":"string"}}})";
    def.examples = {R"({"op":"script.refs","event":"door_open"})", R"({"op":"script.refs","graph":"g","variable":"score"})",
                    R"({"op":"script.refs","text":"respawn"})"};
    def.undoable = false;
    def.check = [](const OpContext&, const Json&) { return Status{}; };
    def.run = run_refs;
    register_op(std::move(def));
    return true;
}();

}  // namespace
}  // namespace echo::agent
