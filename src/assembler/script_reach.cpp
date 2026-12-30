#include <echo/assembler/script_reach.hpp>

#include <echo/assembler/script_stage.hpp>
#include <echo/codecs/emitters.hpp>
#include <echo/scripting/graph_commands.hpp>

#include <algorithm>
#include <array>
#include <string_view>
#include <unordered_map>

namespace echo {
namespace {

using script::AuthoredGraph;
using script::GraphNode;
using script::PinType;

constexpr std::string_view kIdToActor = "NodeIDToActorExpression";

// Value nodes whose object is one another value names, or one that no plain scenery can be: a player, a held or pooled
// object, a screen part, whatever set off an event. Any other source of an object counts as "could be any object".
constexpr std::array<std::string_view, 19> kKnownActorSources{
    "SelectActor", kIdToActor, "ActorExpression", "ActorNodeIDExpression", "BlackboardActorExpression",
    "ExternalScriptActorExpression", "EventActivatingActorNodeIDExpression", "R15HeldObjectActorNodeIdExpression",
    "R15NetUserIdToActorExpression", "R15NetPooledActorGenerateIdExpression", "R15DetectedThrownObjectActorNameExpression",
    "R15NetPooledActorQueryExpression", "R15LayoutFindUIActorExpression", "R15Layout2buttonFindUIActorExpression",
    "R15Layout2fingerbuttonspreadFindUIActorExpression", "R15Layout2palmbuttonspreadFindUIActorExpression",
    "R15Layout3buttonFindUIActorExpression", "R15LayoutSinglepalmbuttonFindUIActorExpression",
    "R15LayoutStacked2widebuttonFindUIActorExpression"};

class Collector {
public:
    explicit Collector(const ScriptReachInput& in) : in_(in), ids_(node_ids(*in.document)) {}

    ScriptReach run() {
        for (const model::Actor& actor : in_.document->actors) components(actor);
        if (in_.graphs != nullptr) {
            for (const std::string& name : in_.graphs->names())
                if (const std::shared_ptr<const AuthoredGraph> g = in_.graphs->get(name)) graph(name, *g);
        }
        for (const CompiledScript& c : in_.scripts) {
            script_ = c.graph;
            module_bytes(c.bytes());
        }
        for (std::size_t i = 0; i < in_.files.size(); ++i) {
            script_ = i < in_.file_names.size() ? in_.file_names[i] : std::string();
            module_bytes(in_.files[i]);
        }
        add_descendants();
        for (const auto& [actor, script] : found_) out_.actors.push_back(actor);
        std::ranges::sort(out_.actors);
        for (const u64 actor : out_.actors) out_.scripts.push_back(std::move(found_.at(actor)));
        return std::move(out_);
    }

private:
    static std::vector<u64> node_ids(const model::Document& doc) {
        std::vector<u64> ids;
        ids.reserve(doc.actors.size());
        for (const model::Actor& a : doc.actors) ids.push_back(static_cast<u64>(a.nodeid));
        return ids;
    }

    void id(u64 value) {
        if (ids_.contains(value)) found_.try_emplace(value, script_);
    }
    void name(std::string_view text) { id(static_cast<u64>(rad_hash(text))); }

    void components(const model::Actor& actor) {
        const u64  self = static_cast<u64>(actor.nodeid);
        if (in_.hosts != nullptr) {
            if (!in_.hosts->contains(self)) return;
            id(self);
        }
        const auto other = [&](u64 value) {
            if (value != self) id(value);
        };
        for (const model::ComponentInstance& c : actor.components) {
            for (const auto& [field, value] : c.fields) {
                if (field == codecs::copied_from_field()) continue;   // the editor's note on a copy; it never ships
                if (const auto* v = std::get_if<u64>(&value.v)) other(*v);
                else if (const auto* s = std::get_if<Symbol64>(&value.v)) other(static_cast<u64>(*s));
                else if (const auto* bytes = std::get_if<std::vector<u8>>(&value.v)) ids_.scan(*bytes, other);
            }
        }
    }

    // A module names an object by its id, or builds the id from a text it holds.
    void module_bytes(std::span<const u8> bytes) {
        ids_.scan(bytes, [&](u64 value) { found_.try_emplace(value, script_); });
        std::size_t start = 0;
        for (std::size_t at = 0; at <= bytes.size(); ++at) {
            if (at < bytes.size() && bytes[at] >= 0x20 && bytes[at] < 0x7F) continue;
            if (at - start >= 3) name({reinterpret_cast<const char*>(bytes.data()) + start, at - start});
            start = at + 1;
        }
    }

    void literal(const script::Literal& lit) {
        if (lit.type == PinType::Actor) id(script::lowered_actor(*in_.document, lit).value_or(0));
        else if (lit.type == PinType::Text || lit.type == PinType::FixedText) name(lit.text);
        else id(lit.bits);
    }

    void could_be_any(const std::string& graph_name) {
        if (!out_.any_actor.empty()) return;
        out_.any_script = graph_name;
        out_.any_actor = "The script '" + graph_name + "' picks an object while the game runs, so it could be any object of the map.";
    }

    static const script::VarKind* variable_kind(const AuthoredGraph& g, std::string_view variable) {
        for (const script::GraphVariable& v : g.variables)
            if (v.name == variable) return &v.kind;
        return nullptr;
    }

    // Whether what arrives at this input is used as an object.
    bool takes_actor(const AuthoredGraph& g, const GraphNode& n, std::string_view port) const {
        if (n.type == script::kRawType) return false;   // stock content: its module's bytes name what it reaches
        if (n.type == kIdToActor) return true;
        if (n.type == script::kSetVariableType) {
            const script::VarKind* kind = variable_kind(g, n.variable);
            return kind == nullptr || *kind == script::VarKind::Actor;
        }
        if (n.type == script::kCallFunctionType) {
            for (const script::GraphFunction& f : g.functions)
                if (f.name == n.variable)
                    for (const script::FunctionParamDecl& p : f.params)
                        if (p.name == port) return p.kind == script::VarKind::Actor;
            return true;
        }
        const script::NodeTypeInfo* type = in_.catalog != nullptr ? in_.catalog->find(n.type) : nullptr;
        if (type == nullptr) return true;
        for (const script::CatalogPort& p : type->ports)
            if (!p.output && p.name == port) return p.type == PinType::Actor;
        return true;
    }

    static bool known_source(const AuthoredGraph& g, const GraphNode* from) {
        if (from == nullptr) return false;
        if (from->type == script::kGetVariableType) {
            const script::VarKind* kind = variable_kind(g, from->variable);
            return kind != nullptr && *kind == script::VarKind::Actor;
        }
        return std::ranges::find(kKnownActorSources, from->type) != kKnownActorSources.end();
    }

    void graph(const std::string& graph_name, const AuthoredGraph& g) {
        script_ = graph_name;
        for (const GraphNode& n : g.nodes) {
            for (const auto& [port, lit] : n.literals) literal(lit);
            // Only the built module says what a raw node names.
            if (n.raw && (in_.scripts.empty() || n.raw->node.type_class == "NODEIDTOACTOREXPRESSION")) could_be_any(graph_name);
        }
        for (const script::GraphVariable& v : g.variables) {
            if (v.initial) id(*v.initial);
            if (v.initial_text) name(*v.initial_text);
        }
        for (const script::TargetSet& set : g.target_sets)
            for (const script::ObjectRow& row : set.rows) literal(row.actor);
        for (const auto& [key, bytes] : g.literal_pool) module_bytes(bytes);

        for (const script::DataLink& link : g.data) {
            const GraphNode* to = g.node(link.to);
            if (to != nullptr && takes_actor(g, *to, link.in_port) && !known_source(g, g.node(link.from))) could_be_any(graph_name);
        }
        for (const script::VariableRead& read : g.reads) {
            const GraphNode* to = g.node(read.node);
            if (to == nullptr || !takes_actor(g, *to, read.port)) continue;
            const script::VarKind* kind = variable_kind(g, read.variable);
            if (kind == nullptr || *kind != script::VarKind::Actor) could_be_any(graph_name);
        }
    }

    // What a script moves or hides takes its children along.
    void add_descendants() {
        std::unordered_map<ActorId, const model::Actor*> by_id;
        for (const model::Actor& a : in_.document->actors) by_id.emplace(a.id, &a);
        std::unordered_map<u64, std::string> children;
        for (const model::Actor& a : in_.document->actors) {
            const model::Actor* up = &a;
            for (std::size_t steps = 0; up->parent && steps < by_id.size(); ++steps) {
                const auto parent = by_id.find(*up->parent);
                if (parent == by_id.end()) break;
                up = parent->second;
                if (const auto held = found_.find(static_cast<u64>(up->nodeid)); held != found_.end()) {
                    children.emplace(static_cast<u64>(a.nodeid), held->second);
                    break;
                }
            }
        }
        found_.merge(children);
    }

    const ScriptReachInput& in_;
    IdScan                  ids_;
    std::unordered_map<u64, std::string> found_;   // the script that named it first
    std::string             script_;   // the one being read; empty for components
    ScriptReach             out_;
};

}  // namespace

bool ScriptReach::reaches(u64 nodeid) const { return !any_actor.empty() || std::ranges::binary_search(actors, nodeid); }

ScriptReach script_reach(const ScriptReachInput& in) { return Collector(in).run(); }

}  // namespace echo
