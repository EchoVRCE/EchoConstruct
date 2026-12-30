// The `graph_view` entity: how the Graph panel shows one graph, which is view state and never part of the graph or the
// map. The panel reads it every frame (graph_panel.hpp); the assistant reads it with find / describe and sets it with
// set_fields, so both change the same switch.
#include <map>
#include <memory>
#include <string>
#include <string_view>

#include <echo/scripting/graph_commands.hpp>
#include <ui/session.hpp>

#include "agent/entity_registry.hpp"
#include "agent/json_util.hpp"
#include "agent/op_registry.hpp"

// Declared for the panel in graph_panel.hpp, which echo_agent cannot include (it pulls in ImGui).
namespace echo::shell {
bool graph_view_hide_unwired(std::string_view graph);
void set_graph_view_hide_unwired(std::string_view graph, bool on);

namespace {

std::map<std::string, bool, std::less<>>& hide_unwired_by_graph() {
    static std::map<std::string, bool, std::less<>> by_graph;
    return by_graph;
}

}  // namespace

bool graph_view_hide_unwired(std::string_view graph) {
    const auto& by_graph = hide_unwired_by_graph();
    const auto  it = by_graph.find(graph);
    return it != by_graph.end() && it->second;
}

void set_graph_view_hide_unwired(std::string_view graph, bool on) {
    auto& by_graph = hide_unwired_by_graph();
    if (const auto it = by_graph.find(graph); it != by_graph.end()) {
        it->second = on;
    } else {
        by_graph.emplace(std::string(graph), on);
    }
}

}  // namespace echo::shell

namespace echo::agent {
namespace {

constexpr std::string_view kHideUnwired = "hide_unwired";

class GraphViewAdapter final : public EntityAdapter {
public:
    std::string_view kind() const override { return "graph_view"; }
    std::string_view summary() const override {
        return "How the Script page shows one graph (id: the graph's name). hide_unwired: the panel's \"Hide unwired "
               "pins\" switch, off by default; on, value pins with no wire, no variable and no value set are not drawn. "
               "View state only: never saved in the graph or the map.";
    }
    std::vector<FieldDescriptor> kind_fields() const override {
        FieldDescriptor d;
        d.label = std::string(kHideUnwired);
        d.type = FieldType::Bool;
        d.editable = true;
        return {std::move(d)};
    }
    void enumerate(const EntityScope& scope, const std::function<bool(Entity&&)>& emit) const override {
        if (scope.shell == nullptr || !scope.unscoped) return;
        const std::shared_ptr<script::GraphStore>& store = scope.shell->session().graphs();
        if (!store) return;
        for (const std::string& name : store->names()) {
            Entity e;
            e.id = name;
            if (!emit(std::move(e))) return;
        }
    }
    FieldRead read(const EntityScope&, const Entity& e, const FieldDescriptor& d) const override {
        FieldRead r;
        if (d.label == kHideUnwired)
            if (const auto graph = e.id.text_form()) r.value = Json(shell::graph_view_hide_unwired(*graph));
        return r;
    }
    Status write(OpContext& ctx, const Entity& e, const Json& fields) const override {
        Status status;
        std::string_view graph;   // a graph view's id is its graph's name
        if (const auto graph_text = e.id.text_form()) {
            graph = *graph_text;
        } else {
            status.add(agent_error("E_TARGET_UNKNOWN", "graph_view: the id names no graph", {}));
            return status;
        }
        for (std::size_t i = 0; fields.is_object() && i < fields.keys().size(); ++i) {
            if (fields.keys()[i] != kHideUnwired) {
                status.add(agent_error("E_FIELD_UNKNOWN", "graph_view: no field " + fields.keys()[i] + "; the field is hide_unwired", {}));
            } else if (!fields.items()[i].is_bool()) {
                status.add(agent_error("E_FIELD_RANGE", "graph_view: hide_unwired is true or false", {}));
            }
        }
        if (!status.ok() || ctx.dry_run) return status;   // view state, not a document edit: nothing to roll back
        for (std::size_t i = 0; i < fields.keys().size(); ++i) shell::set_graph_view_hide_unwired(graph, fields.items()[i].as_bool());
        return status;
    }
    std::vector<std::string_view> written_labels() const override { return {kHideUnwired}; }
};

const bool registered = [] {
    register_entity_adapter(std::make_unique<GraphViewAdapter>());
    return true;
}();

}  // namespace
}  // namespace echo::agent
