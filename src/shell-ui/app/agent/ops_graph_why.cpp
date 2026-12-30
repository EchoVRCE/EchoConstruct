// "Why didn't this run?" for the agent: the Graph panel's findings as entities of kind "graph_finding", read with the
// generic find and describe. There is nothing to set: a finding changes when the graph does.
#include <algorithm>
#include <charconv>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <echo/scripting/graph_why.hpp>

#include "agent/entity_registry.hpp"
#include "agent/script_graphs.hpp"

namespace echo::agent {
namespace {

using script::FindingsCache;
using script::WhyLine;

constexpr std::string_view kPrefix = "why:";
constexpr std::string_view kNodePrefix = "n:";   // a node's own handle is taken too

struct FindingRef {
    std::string graph;
    u32         node{};   // 0: the graph as a whole
};

std::string finding_handle(std::string_view graph, u32 node) { return std::string(kPrefix) + std::string(graph) + "/" + std::to_string(node); }

std::optional<FindingRef> parse_handle(std::string_view id) {
    if (id.starts_with(kPrefix)) id.remove_prefix(kPrefix.size());
    else if (id.starts_with(kNodePrefix)) id.remove_prefix(kNodePrefix.size());
    else return std::nullopt;
    const std::size_t slash = id.rfind('/');
    if (slash == std::string_view::npos || slash == 0) return std::nullopt;
    FindingRef ref{std::string(id.substr(0, slash))};
    const std::string_view number = id.substr(slash + 1);
    const auto [end, ec] = std::from_chars(number.data(), number.data() + number.size(), ref.node);
    if (ec != std::errc{} || end != number.data() + number.size()) return std::nullopt;
    return ref;
}

std::shared_ptr<const FindingsCache::Entry> findings_of(const ui::EditorController& c, std::string_view graph) {
    const std::shared_ptr<script::GraphStore>& store   = c.session().graphs();
    const script::NodeCatalog*                 catalog = script_node_catalog();
    if (!store || catalog == nullptr || script::why_mutant("why-agent-hides-findings")) return nullptr;
    const std::string map = script_map_name(c);
    return script::findings_cache().get({*store, c.document(), c.counters().publishes, *catalog, &level_events(c), map}, graph);
}

// The existing op that applies a line's fix, as the agent would send it.
std::string fix_op(const WhyLine& line, std::string_view graph) {
    Json op = Json::object();
    op.set("graph", std::string(graph));
    switch (line.fix) {
        case script::WhyFix::None: return {};
        case script::WhyFix::Attach:
            op.set("op", "graph.attach");
            op.set("actor", "level_host");
            return op.dump();
        case script::WhyFix::RemoveNode: {
            Json nodes = Json::array();
            nodes.push(Json(line.node));
            op.set("op", "graph.remove_nodes");
            op.set("nodes", std::move(nodes));
            return op.dump();
        }
        case script::WhyFix::AddSendEvent:
            op.set("op", "graph.add_node");
            op.set("type", std::string(script::kSendEventType));
            return op.dump() + " with its event set to the event the line names, wired from a step that runs";
        case script::WhyFix::AddSetVariable:
            op.set("op", "graph.add_node");
            op.set("type", std::string(script::kSetVariableType));
            return op.dump() + " set to the variable '" + line.variable + "', wired from a step that runs";
    }
    return {};
}

std::string joined(const std::vector<std::string>& parts) {
    std::string out;
    for (const std::string& p : parts) out += (out.empty() ? "" : "\n") + p;
    return out;
}

FieldDescriptor finding_field(std::string label, FieldType type) {
    FieldDescriptor d;
    d.label        = std::move(label);
    d.type         = type;
    d.why_readonly = "a finding is worked out from the graph and the level; change those and it changes";
    return d;
}

class FindingAdapter final : public EntityAdapter {
public:
    std::string_view kind() const override { return "graph_finding"; }
    std::string_view summary() const override {
        return "Why a script graph, or one node of it, does not run in the game (id \"why:<graph>/<node>\", node 0 for the graph as a "
               "whole; a node's own id \"n:<graph>/<node>\" is taken too). find lists what the Script page marks: a graph on no object, an "
               "event nothing sends, a step no wire leads into, a Branch that always leaves the same way, a condition on a variable "
               "nothing sets, and the Check's issues and warnings. describe answers for any node: Why holds every reason it never runs, "
               "or says that nothing stops it. Stops is true when something certainly keeps it from running. Fix is the op that applies "
               "the offered fix. Worked out from the graph and the level alone, without running the game.";
    }
    std::vector<FieldDescriptor> kind_fields() const override {
        return {finding_field("Graph", FieldType::Text), finding_field("Node", FieldType::Number), finding_field("Stops", FieldType::Bool),
                finding_field("Why", FieldType::Text),   finding_field("Findings", FieldType::Text), finding_field("Kinds", FieldType::Text),
                finding_field("Fix", FieldType::Text)};
    }
    bool entity_fields_read_only() const override { return true; }
    void enumerate(const EntityScope& scope, const std::function<bool(Entity&&)>& emit) const override {
        // A finding has no place in the world, so a `where` query never matches one.
        if (scope.shell == nullptr || !scope.unscoped) return;
        const std::shared_ptr<script::GraphStore>& store = scope.shell->session().graphs();
        if (!store) return;
        for (const std::string& name : store->names()) {
            const std::shared_ptr<const FindingsCache::Entry> entry = findings_of(*scope.shell, name);
            if (!entry) continue;
            std::optional<u32> last;
            for (const WhyLine& line : entry->findings.lines) {
                if (last == line.node) continue;
                last = line.node;
                Entity e;
                e.id  = finding_handle(name, line.node);
                e.key = {line.node, 0, 0};
                if (!emit(std::move(e))) return;
            }
        }
    }
    std::optional<Entity> resolve(const EntityScope& scope, std::string_view id, std::string_view) const override {
        const std::optional<FindingRef> ref = parse_handle(id);
        if (!ref || scope.shell == nullptr) return std::nullopt;
        const std::shared_ptr<const FindingsCache::Entry> entry = findings_of(*scope.shell, ref->graph);
        if (!entry || (ref->node != 0 && entry->graph->node(ref->node) == nullptr)) return std::nullopt;
        Entity e;
        e.id  = finding_handle(ref->graph, ref->node);
        e.key = {ref->node, 0, 0};
        return e;
    }
    FieldRead read(const EntityScope& scope, const Entity& e, const FieldDescriptor& d) const override {
        std::optional<FindingRef> ref;
        if (const auto handle = e.id.text_form()) ref = parse_handle(*handle);   // a finding's handle is text
        if (!ref || scope.shell == nullptr) return {};
        const std::shared_ptr<const FindingsCache::Entry> entry = findings_of(*scope.shell, ref->graph);
        if (!entry) return {};
        const std::span<const WhyLine> here = entry->findings.of(ref->node);
        // The graph as a whole is stopped by its own lines; a node by everything on the way to it.
        const std::vector<WhyLine> why = ref->node == 0 ? std::vector<WhyLine>(here.begin(), here.end()) : script::why_not_run(entry->findings, ref->node);
        FieldRead out;
        if (d.label == "Graph") {
            out.value = Json(ref->graph);
        } else if (d.label == "Node") {
            out.value = Json(static_cast<double>(ref->node));
        } else if (d.label == "Stops") {
            out.value = Json(std::ranges::any_of(why, &WhyLine::stops));
        } else if (d.label == "Why" || d.label == "Findings" || d.label == "Kinds" || d.label == "Fix") {
            std::vector<std::string> parts;
            const std::span<const WhyLine> lines = d.label == "Findings" ? here : std::span<const WhyLine>(why);
            for (const WhyLine& line : lines) {
                std::string part = d.label == "Kinds" ? std::string(script::why_kind_name(line.kind)) : d.label == "Fix" ? fix_op(line, ref->graph) : line.text;
                if (!part.empty() && std::ranges::find(parts, part) == parts.end()) parts.push_back(std::move(part));
            }
            out.value = Json(joined(parts));
        }
        return out;
    }
};

const bool registered = [] {
    register_entity_adapter(std::make_unique<FindingAdapter>());
    return true;
}();

}  // namespace
}  // namespace echo::agent
