#include <echo/scripting/model_parts.hpp>

#include <algorithm>

#include <echo/codecs/emitters.hpp>
#include <echo/document-model/document.hpp>
#include <echo/foundation/primitives.hpp>

namespace echo::script {
namespace {

constexpr u64 kAny = ~0ull;   // the game takes the object's first part of the kind

std::vector<const model::Actor*> running(const model::Document& doc, std::string_view asset) {
    static const CsNameHash scripts = codecs::system_of_type("CScriptCRWin10");
    std::vector<const model::Actor*> out;
    const Result<model::FieldRef> ref = model::FieldAccess::resolve(scripts, "scriptasset");
    if (!ref.has_value()) return out;
    const u64 wanted = static_cast<u64>(rad_hash(asset));
    for (const model::Actor& actor : doc.actors) {
        const bool runs = std::ranges::any_of(actor.components, [&](const model::ComponentInstance& c) {
            if (c.system != scripts) return false;
            const model::FieldValue* value = model::FieldAccess::read(c, ref.value());
            const u64* held = value != nullptr ? std::get_if<u64>(&value->v) : nullptr;
            return held != nullptr && *held == wanted;
        });
        if (runs) out.push_back(&actor);
    }
    return out;
}

bool wired(const AuthoredGraph& g, u32 node, std::string_view port) {
    return std::ranges::any_of(g.data, [&](const DataLink& l) { return l.to == node && l.in_port == port; }) ||
           std::ranges::any_of(g.reads, [&](const VariableRead& r) { return r.node == node && r.port == port; });
}

std::vector<const model::Actor*> objects_of(const AuthoredGraph& g, const GraphNode& node, const model::Document& doc, std::string_view asset) {
    if (wired(g, node.id, "actor")) return {};
    const auto set = node.literals.find("actor");
    if (set == node.literals.end() || (set->second.bits == 0 && !set->second.external && !set->second.game_none)) return running(doc, asset);
    const model::Actor* named = referenced_actor(doc, set->second);
    return named != nullptr ? std::vector{named} : std::vector<const model::Actor*>{};
}

// The part's name to switch on all of `objects`; nullopt when one of them has none, or has a part the step itself can switch.
std::optional<u64> instance_of(const std::vector<const model::Actor*>& objects, u64 asked) {
    if (objects.empty()) return std::nullopt;
    std::vector<ModelParts> parts;
    for (const model::Actor* object : objects) parts.push_back(model_parts(*object));
    if (std::ranges::any_of(parts, [](const ModelParts& p) { return !p.models.empty() || p.instances.empty(); })) return std::nullopt;
    const auto all_have = [&](u64 name) { return std::ranges::all_of(parts, [&](const ModelParts& p) { return std::ranges::find(p.instances, name) != p.instances.end(); }); };
    if (all_have(asked)) return asked;
    const u64 first = parts.front().instances.front();
    return all_have(first) ? first : kAny;
}

void rename_input(AuthoredGraph& g, u32 node, std::string_view from, const std::string& to) {
    for (DataLink& l : g.data)
        if (l.to == node && l.in_port == from) l.in_port = to;
    for (VariableRead& r : g.reads)
        if (r.node == node && r.port == from) r.port = to;
    for (GraphOperatorOrder& o : g.operator_orders)
        if (o.node == node && o.port == from) o.port = to;
}

}  // namespace

ModelParts model_parts(const model::Actor& actor) {
    static const CsNameHash models = codecs::system_of_type("CModelCRWin10"), instances = codecs::system_of_type("CInstanceModelCRWin10");
    ModelParts out;
    for (const model::ComponentInstance& c : actor.components) {
        if (c.system == models) out.models.push_back(static_cast<u64>(c.instance_name));
        if (c.system == instances) out.instances.push_back(static_cast<u64>(c.instance_name));
        out.fixed |= c.system == codecs::static_instance_system();
    }
    return out;
}

NeededPart needed_part(std::string_view step) {
    if (step.starts_with("SetInstanceModel")) return NeededPart::Instance;
    static constexpr std::string_view kModelSteps[] = {kShowModelType, "ShowModelLightNode", "EnableModelSceneSetNode", "ModelSetOutlineModeNode", "FadeModelLightsNode"};
    const bool model = std::ranges::find(kModelSteps, step) != std::end(kModelSteps) || step.starts_with("SetModelLight") ||
                       step.starts_with("SetModelOffset") || step.starts_with("SetMaterialProperty");
    return model ? NeededPart::Model : NeededPart::None;
}

std::string_view part_port(NeededPart part) { return part == NeededPart::Instance ? "instancemodel" : "model"; }

std::optional<AuthoredGraph> with_instance_switches(const AuthoredGraph& g, const model::Document& doc, std::string_view asset) {
    std::optional<AuthoredGraph> out;
    for (const GraphNode& node : g.nodes) {
        if (node.type != kShowModelType) continue;
        const auto               asked = node.literals.find("model");
        const std::optional<u64> part  = instance_of(objects_of(g, node, doc, asset), asked != node.literals.end() ? asked->second.bits : kAny);
        if (!part) continue;
        if (!out) out = g;
        GraphNode& step = *out->node(node.id);
        step.type = "EnableComponentNode";
        if (auto show = step.literals.extract("show")) {
            show.key() = "enable";
            step.literals.insert(std::move(show));
        }
        step.literals.erase("model");
        static const u64 kInstanceModel = static_cast<u64>(rad_hash("InstanceModel"));
        step.literals["type"]      = {.type = PinType::Symbol, .bits = kInstanceModel};
        step.literals["component"] = {.type = PinType::Symbol, .bits = *part};
        step.literals["gamespace"] = {.type = PinType::Symbol, .bits = kAny};
        // The name of another kind of part, whoever works it out, is no use here.
        std::erase_if(out->data, [&](const DataLink& l) { return l.to == node.id && l.in_port == "model"; });
        std::erase_if(out->reads, [&](const VariableRead& r) { return r.node == node.id && r.port == "model"; });
        std::erase_if(out->operator_orders, [&](const GraphOperatorOrder& o) { return o.node == node.id && o.port == "model"; });
        rename_input(*out, node.id, "show", "enable");
    }
    return out;
}

}  // namespace echo::script
