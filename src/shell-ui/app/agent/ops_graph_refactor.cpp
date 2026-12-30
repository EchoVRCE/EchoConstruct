// W7-DATA-VARS: graph variables for the agent. A variable is an entity (id "gv:<name>@<graph>"): find and describe
// list it with its kind, starting value and uses, and set_fields renames it or sets what it starts with, the same
// edits the Variables card makes. graph.rename and graph.promote_wire are the two refactors with no field to set.

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <memory>

#include <echo/scripting/graph_refactor.hpp>
#include <ui/session.hpp>

#include "entity_registry.hpp"
#include "op_registry.hpp"
#include "script_graphs.hpp"

namespace echo::agent {

namespace {

using script::AuthoredGraph;
using script::Edit;
using GraphPtr = std::shared_ptr<const AuthoredGraph>;

constexpr std::string_view kVariablePrefix = "gv:";

Status refused(std::string code, std::string message) { return Status(std::vector{agent_error(std::move(code), std::move(message))}); }

std::string variable_handle(std::string_view name, std::string_view graph) {
    return std::string(kVariablePrefix) + std::string(name) + "@" + std::string(graph);
}
std::string node_handle(std::string_view graph, u32 id) { return "n:" + std::string(graph) + "/" + std::to_string(id); }

struct VariableRef {
    std::string name, graph;
};

std::optional<VariableRef> parse_variable_handle(std::string_view handle) {
    if (!handle.starts_with(kVariablePrefix)) return std::nullopt;
    handle.remove_prefix(kVariablePrefix.size());
    const std::size_t at = handle.find('@');
    if (at == std::string_view::npos || at == 0 || at + 1 == handle.size()) return std::nullopt;
    return VariableRef{std::string(handle.substr(0, at)), std::string(handle.substr(at + 1))};
}

const script::GraphVariable* find_variable(const AuthoredGraph& g, std::string_view name) {
    const auto it = std::ranges::find(g.variables, name, &script::GraphVariable::name);
    return it == g.variables.end() ? nullptr : &*it;
}

struct Target {
    std::shared_ptr<script::GraphStore> store;
    std::string                         name;
    GraphPtr                            graph;
};

// The graphs the Graph panel can edit are the ones in the level's store: authored graphs and opened stock scripts.
Result<Target> editable_graph(const ui::EditorController& shell, const std::string& name) {
    const auto fail = [](std::string code, std::string message) {
        return Result<Target>(std::vector<Diagnostic>{agent_error(std::move(code), std::move(message))});
    };
    if (name.empty()) return fail("E_ARGS", "graph.* ops need \"graph\"");
    const std::shared_ptr<script::GraphStore>& store = shell.session().graphs();
    if (!store) return fail("E_UNAVAILABLE", "No level is open");
    if (GraphPtr g = store->get(name)) return Target{store, name, std::move(g)};
    return fail("E_GRAPH_UNKNOWN", "No graph \"" + name + "\" is open for editing; open a stock script with graph.open_stock or make one with graph.create");
}

Status submit(OpContext& ctx, const Target& t, AuthoredGraph after, std::string label) {
    persist::AuthoredCommand authored{std::make_unique<script::GraphEditCommand>(t.store, t.name, t.graph, std::make_shared<const AuthoredGraph>(std::move(after)), label),
                                      persist::JournaledCommand{std::string(ui::kGraphEditKind), {}}};
    return ctx.shell.submit_command(std::move(authored), std::move(label));
}

Result<OpResult> failed_from(const std::span<const Diagnostic> diagnostics) {
    return Result<OpResult>(std::vector<Diagnostic>(diagnostics.begin(), diagnostics.end()));
}

std::string numbers_text(const std::vector<double>& numbers) {
    std::string out;
    for (const double n : numbers) {
        char buf[32];
        std::snprintf(buf, sizeof buf, "%.9g", n);
        out += (out.empty() ? "" : " ") + std::string(buf);
    }
    return out;
}

// "2.5", "1 -2 0.5", "true": the numbers a Start text names; nullopt when a word is none of those.
std::optional<std::vector<double>> parse_numbers(std::string_view text) {
    std::vector<double> out;
    for (std::size_t at = 0; at < text.size();) {
        if (text[at] == ' ' || text[at] == ',') {
            ++at;
            continue;
        }
        const std::size_t      end  = std::min(text.find_first_of(" ,", at), text.size());
        const std::string_view word = text.substr(at, end - at);
        double                 n    = 0;
        if (word == "true" || word == "false") {
            n = word == "true" ? 1 : 0;
        } else if (const auto [ptr, ec] = std::from_chars(word.data(), word.data() + word.size(), n); ec != std::errc{} || ptr != word.data() + word.size()) {
            return std::nullopt;
        }
        out.push_back(n);
        at = end;
    }
    return out;
}

Edit set_start(const AuthoredGraph& g, const script::GraphVariable& v, const std::string& text) {
    if (v.kind == script::VarKind::String) return script::set_variable_text(g, v.name, text);
    const auto numbers = parse_numbers(text);
    if (!numbers) return {std::nullopt, "Start takes numbers separated by spaces (or true / false), and \"" + text + "\" is not one."};
    return script::set_variable_numbers(g, v.name, *numbers);
}

FieldDescriptor variable_field(std::string label, FieldType type, bool editable, std::string why = {}) {
    FieldDescriptor d;
    d.label        = std::move(label);
    d.type         = type;
    d.editable     = editable;
    d.why_readonly = std::move(why);
    return d;
}

class VariableAdapter final : public EntityAdapter {
public:
    std::string_view kind() const override { return "graph_variable"; }
    std::string_view summary() const override {
        return "Variables of the level's script graphs (id \"gv:<name>@<graph>\"), as the Script page's Variables card lists them. "
               "set_fields {Name} renames one and every node and input that uses it, one undo step; {Start} sets what it holds when "
               "the script starts: a text for a text variable, else numbers separated by spaces (one per lane of a vector; true / "
               "false for a true/false). Used by lists the nodes that read or store it. Add with graph.add_variable, remove with "
               "graph.remove_variable.";
    }
    std::vector<FieldDescriptor> kind_fields() const override {
        return {variable_field("Graph", FieldType::Text, false, "a variable stays on the graph it was made on"),
                variable_field("Name", FieldType::Text, true),
                variable_field("Kind", FieldType::Text, false, "a variable's kind is set when it is added"),
                variable_field("Start", FieldType::Text, true),
                variable_field("Uses", FieldType::Number, false, "counted from the graph"),
                variable_field("Used by", FieldType::Text, false, "listed from the graph")};
    }
    std::vector<std::string_view> written_labels() const override { return {"Name", "Start"}; }
    void enumerate(const EntityScope& scope, const std::function<bool(Entity&&)>& emit) const override {
        // A variable has no place in the world, so a `where` query never matches one.
        if (scope.shell == nullptr || !scope.unscoped) return;
        const std::shared_ptr<script::GraphStore>& store = scope.shell->session().graphs();
        if (!store) return;
        for (const std::string& name : store->names()) {
            const GraphPtr g = store->get(name);
            if (!g) continue;
            for (std::size_t i = 0; i < g->variables.size(); ++i) {
                Entity e;
                e.id  = variable_handle(g->variables[i].name, name);
                e.key = {i, 0, 0};
                if (!emit(std::move(e))) return;
            }
        }
    }
    std::optional<Entity> resolve(const EntityScope& scope, std::string_view id, std::string_view) const override {
        if (scope.shell == nullptr || lookup(*scope.shell, id) == nullptr) return std::nullopt;
        Entity e;
        e.id = std::string(id);
        return e;
    }
    FieldRead read(const EntityScope& scope, const Entity& e, const FieldDescriptor& d) const override {
        if (scope.shell == nullptr) return {};
        GraphPtr                     g;
        std::string_view handle;   // a variable's handle is text
        if (const auto handle_text = e.id.text_form()) handle = *handle_text;
        else return {};
        const script::GraphVariable* v = lookup(*scope.shell, handle, &g);
        if (v == nullptr) return {};
        const VariableRef ref = *parse_variable_handle(handle);
        FieldRead         out;
        if (d.label == "Graph") out.value = Json(ref.graph);
        else if (d.label == "Name") out.value = Json(v->name);
        else if (d.label == "Kind") out.value = Json(std::string(script::variable_kind_label(v->kind)));
        else if (d.label == "Start") {
            if (v->kind == script::VarKind::String) out.value = Json(v->initial_text.value_or(""));
            else if (const auto numbers = script::variable_numbers(*v)) out.value = Json(numbers_text(*numbers));
        } else if (d.label == "Uses" || d.label == "Used by") {
            const std::vector<script::VariableUse> uses = script::variable_uses(*g, v->name);
            if (d.label == "Uses") {
                out.value = Json(static_cast<double>(uses.size()));
            } else {
                std::string nodes;
                for (const script::VariableUse& use : uses) {
                    nodes += (nodes.empty() ? "" : ", ") + node_handle(ref.graph, use.node) + (use.port.empty() ? "" : " '" + use.port + "'");
                }
                out.value = Json(std::move(nodes));
            }
        }
        return out;
    }
    Status write(OpContext& ctx, const Entity& e, const Json& fields) const override {
        std::optional<VariableRef> ref;
        if (const auto handle = e.id.text_form()) ref = parse_variable_handle(*handle);
        if (!ref) return refused("E_TARGET_UNKNOWN", "No variable \"" + ui::shown_key_text(e.id, ctx.shell.session().names(), &ctx.shell.document()) + "\"");
        Result<Target> target = editable_graph(ctx.shell, ref->graph);
        if (!target.ok()) return Status(std::vector<Diagnostic>(target.diagnostics().begin(), target.diagnostics().end()));
        const Target& t = target.value();
        if (find_variable(*t.graph, ref->name) == nullptr) {
            return refused("E_TARGET_GONE", "Variable '" + ref->name + "' was removed or renamed earlier in this batch");
        }
        // Start before Name, so both land on the variable the id names.
        Edit edit{*t.graph, {}};
        for (const std::string_view label : {"Start", "Name"}) {
            const Json& value = fields[std::string(label)];
            if (value.is_null()) continue;
            Edit next = label == "Start" ? set_start(*edit.graph, *find_variable(*edit.graph, ref->name), value.as_string())
                                         : script::rename_variable(*edit.graph, ref->name, value.as_string());
            if (!next.graph && next.unchanged) continue;   // the field already holds it; set_fields' after shows that
            if (!next.graph) return refused("E_GRAPH_REFUSED", next.refusal);
            edit = std::move(next);
        }
        if (*edit.graph == *t.graph) return {};
        return submit(ctx, t, std::move(*edit.graph), "Edit variable " + ref->name);
    }

private:
    static const script::GraphVariable* lookup(const ui::EditorController& shell, std::string_view id, GraphPtr* held = nullptr) {
        const std::optional<VariableRef>           ref   = parse_variable_handle(id);
        const std::shared_ptr<script::GraphStore>& store = shell.session().graphs();
        GraphPtr                                   g     = ref && store ? store->get(ref->graph) : nullptr;
        const script::GraphVariable*               v     = g ? find_variable(*g, ref->name) : nullptr;
        // The store keeps the snapshot alive while nothing edits it, which is as long as a read lasts.
        if (held != nullptr) *held = std::move(g);
        return v;
    }
};

Result<u32> node_arg(const Target& t, const Json& v, const char* key) {
    double id = -1;
    if (v.is_number()) {
        id = v.as_number();
    } else if (const std::string& s = v.as_string(); s.starts_with("n:" + t.name + "/")) {
        const std::string_view digits = std::string_view(s).substr(t.name.size() + 3);
        u32                    parsed = 0;
        if (const auto [ptr, ec] = std::from_chars(digits.data(), digits.data() + digits.size(), parsed); ec == std::errc{} && ptr == digits.data() + digits.size()) {
            id = parsed;
        }
    }
    if (id < 0 || id != std::floor(id) || id > 4294967295.0 || t.graph->node(static_cast<u32>(id)) == nullptr) {
        return Result<u32>(std::vector<Diagnostic>{agent_error("E_NODE_UNKNOWN", "Graph \"" + t.name + "\" has no node " + v.dump() + " (\"" + key + "\")")});
    }
    return static_cast<u32>(id);
}

Result<OpResult> run_rename(OpContext& ctx, const Json& args) {
    Result<Target> target = editable_graph(ctx.shell, args["graph"].as_string());
    if (!target.ok()) return failed_from(target.diagnostics());
    const Target&      t    = target.value();
    const std::string& from = args["variable"].as_string();
    const std::string& to   = args["to"].as_string();
    Edit               edit = script::rename_variable(*t.graph, from, to);
    if (!edit.graph) return failed("E_GRAPH_REFUSED", edit.refusal);
    if (Status s = submit(ctx, t, std::move(*edit.graph), "Rename variable " + from + " to " + to); !s.ok()) return failed_from(s.diagnostics());
    OpResult res;
    res.changed = {variable_handle(to, t.name)};
    return res;
}

Result<OpResult> run_promote_wire(OpContext& ctx, const Json& args) {
    Result<Target> target = editable_graph(ctx.shell, args["graph"].as_string());
    if (!target.ok()) return failed_from(target.diagnostics());
    const Target&                    t   = target.value();
    const script::NodeCatalog* const cat = script_node_catalog();
    if (cat == nullptr) return failed("E_UNAVAILABLE", "The node catalogue is not loaded");
    const Result<u32> from = node_arg(t, args["from"], "from"), to = node_arg(t, args["to"], "to");
    if (!from.ok()) return failed_from(from.diagnostics());
    if (!to.ok()) return failed_from(to.diagnostics());
    const std::string& name  = args["name"].as_string();
    const u32          store = t.graph->next_id();
    Edit edit = script::promote_wire_to_variable(*t.graph, *cat, from.value(), args["out"].as_string(), to.value(), args["in"].as_string(), name);
    if (!edit.graph) return failed("E_GRAPH_REFUSED", edit.refusal);
    if (Status s = submit(ctx, t, std::move(*edit.graph), "Promote wire to variable " + name); !s.ok()) return failed_from(s.diagnostics());
    OpResult res;
    res.added = {variable_handle(name, t.name), node_handle(t.name, store)};
    return res;
}

void add_op(std::string name, std::string signature, std::string summary, std::string example, Result<OpResult> (*run)(OpContext&, const Json&)) {
    OpDef op;
    op.name      = std::move(name);
    op.signature = std::move(signature);
    op.summary   = std::move(summary);
    op.examples  = {std::move(example)};
    op.run       = run;
    register_op(std::move(op));
}

const bool registered = [] {
    add_op("graph.rename", "graph.rename {graph, variable, to}",
           "Renames a graph variable and every node and input that uses it; one undo step. The game keeps knowing it by the "
           "same key, so a level's per-object values stay bound. Refuses a taken or unusable name with the reason.",
           R"({"op":"graph.rename","graph":"g","variable":"count","to":"score"})", run_rename);
    add_op("graph.promote_wire", "graph.promote_wire {graph, from, out, to, in, name}",
           "Turns the data wire from node `from`'s output `out` into node `to`'s input `in` into a new variable `name`: a Set "
           "Variable stores the value right before `to` runs, and `in` reads the variable. Returns the variable and the new node.",
           R"({"op":"graph.promote_wire","graph":"g","from":4,"out":"value","to":7,"in":"amount","name":"held"})", run_promote_wire);
    register_entity_adapter(std::make_unique<VariableAdapter>());
    return true;
}();

}  // namespace

}  // namespace echo::agent
