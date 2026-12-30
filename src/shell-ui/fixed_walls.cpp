#include <ui/fixed_walls.hpp>

#include <algorithm>
#include <unordered_map>

#include <echo/codecs/collision_model.hpp>
#include <echo/codecs/emitters.hpp>
#include <echo/scripting/model_parts.hpp>
#include <echo/scripting/server_program.hpp>
#include <ui/preflight.hpp>

namespace echo::ui {
namespace {

bool wired(const script::AuthoredGraph& graph, u32 node, std::string_view port) {
    return std::ranges::any_of(graph.data, [&](const script::DataLink& l) { return l.to == node && l.in_port == port; }) ||
           std::ranges::any_of(graph.reads, [&](const script::VariableRead& r) { return r.node == node && r.port == port; });
}

u32 wall_use_of(const script::AuthoredGraph& graph, const script::GraphNode& node) {
    for (const char* port : {"type", "component"}) {
        if (wired(graph, node.id, port)) return script::wall_use(node.type, std::nullopt);
        const auto set = node.literals.find(port);
        if (set != node.literals.end() && set->second.bits != 0 && set->second.bits != ~0ull) return script::wall_use(node.type, set->second.bits);
    }
    return script::wall_use(node.type, 0);
}

// Nothing when the script picks it while it runs, or it isn't in this map.
const model::Actor* object_of(const model::Document& doc, const script::AuthoredGraph& graph, const script::GraphNode& node, std::optional<ActorId> host) {
    for (const char* port : script::kObjectPorts) {
        if (wired(graph, node.id, port)) return nullptr;
        const auto set = node.literals.find(port);
        if (set == node.literals.end() || set->second.type != script::PinType::Actor) continue;
        const script::Literal& named = set->second;
        if (named.external) return nullptr;
        if (!named.game_none && named.bits != 0) return script::referenced_actor(doc, named);
        break;
    }
    return host ? model::find_actor(doc, *host) : nullptr;
}

std::optional<FixedWall> fixed_wall(const model::Document& doc, const model::Actor& object, const script::AuthoredGraph& graph, u32 node, bool moves) {
    const auto row = std::ranges::find(object.components, codecs::static_instance_system(), &model::ComponentInstance::system);
    if (row == object.components.end()) return std::nullopt;
    const FixedWall found{object.id, node, imported_static_model(doc, object), moves};
    if (!found.can_move && node <= graph.stock_last_id) return std::nullopt;   // the game's own step on the game's own object
    const std::optional<codecs::ImportedCollision> collision = codecs::imported_collision_of(*row);
    if (found.can_move && !moves && collision && collision->preset == codecs::CollisionPreset::None) return std::nullopt;
    return found;
}

// A step nothing leads to never runs. A script of the game can lead to it by an edge the editor only keeps.
bool led_to(const script::AuthoredGraph& graph, u32 node) {
    return !graph.raw_edges.empty() || std::ranges::any_of(graph.links, [&](const script::ExecLink& l) { return l.to == node; }) ||
           std::ranges::any_of(graph.plays, [&](const script::PlayLink& l) { return l.to == node; });
}

}  // namespace

bool changes_object_light(const script::GraphNode& node) {
    static constexpr std::string_view kSteps[] = {"SetLightIntensityNode", "SetLightColorNode", "SetLightAttenuationNode", "SetLightOffsetNode", "ShowLightNode"};
    return std::ranges::find(kSteps, node.type) != std::end(kSteps);
}

std::vector<u32> object_light_steps(const script::AuthoredGraph& graph) {
    std::vector<u32> out;
    for (const script::GraphNode& node : graph.nodes)
        if (changes_object_light(node) && led_to(graph, node.id)) out.push_back(node.id);
    return out;
}

std::vector<MissingPart> missing_parts(const model::Document& doc, const script::AuthoredGraph& graph, std::span<const ActorId> hosts) {
    std::vector<MissingPart> out;
    for (const script::GraphNode& node : graph.nodes) {
        const script::NeededPart needed = script::needed_part(node.type);
        // The game's own steps are left alone: what they name can come from the game while it runs.
        if (needed == script::NeededPart::None || node.id <= graph.stock_last_id || !led_to(graph, node.id)) continue;
        // One of these stands for many: the export makes one for each object picked, of the right kind.
        if (std::ranges::any_of(graph.target_sets, [&](const script::TargetSet& set) { return std::ranges::find(set.units, node.id) != set.units.end(); })) continue;
        const auto look = [&](std::optional<ActorId> host) {
            const model::Actor* object = object_of(doc, graph, node, host);
            if (object == nullptr || std::ranges::any_of(out, [&](const MissingPart& m) { return m.node == node.id && m.object == object->id; })) return;
            const script::ModelParts parts = script::model_parts(*object);
            const std::vector<u64>&  held  = needed == script::NeededPart::Model ? parts.models : parts.instances;
            if (held.empty()) {
                const bool shown_by_export = node.type == script::kShowModelType && !parts.instances.empty();
                const bool repairable      = node.type == script::kShowModelType && imported_static_model(doc, *object);
                if (!shown_by_export) out.push_back({object->id, node.id, repairable ? MissingPart::Why::Fixed : MissingPart::Why::OtherKind});
                return;
            }
            const std::string port(script::part_port(needed));
            const auto        named = node.literals.find(port);
            if (wired(graph, node.id, port) || named == node.literals.end() || named->second.bits == 0 || named->second.bits == ~0ull) return;
            if (std::ranges::find(held, named->second.bits) == held.end()) out.push_back({object->id, node.id, MissingPart::Why::NoSuchName});
        };
        if (hosts.empty()) look(std::nullopt);
        for (const ActorId host : hosts) look(host);
    }
    return out;
}

bool export_finds_part(const model::Document& doc, const script::AuthoredGraph& graph, const script::GraphNode& node, std::optional<ActorId> host) {
    if (node.type != script::kShowModelType) return false;
    const model::Actor* object = object_of(doc, graph, node, host);
    if (object == nullptr) return false;
    const script::ModelParts parts = script::model_parts(*object);
    return parts.models.empty() && parts.instances.size() == 1;
}

std::optional<FixedWall> fixed_wall_of(const model::Document& doc, const script::AuthoredGraph& graph, const script::GraphNode& node, std::optional<ActorId> host) {
    const u32 use = wall_use_of(graph, node);
    if (use == 0) return std::nullopt;
    const model::Actor* object = object_of(doc, graph, node, host);
    return object != nullptr ? fixed_wall(doc, *object, graph, node.id, use == script::kMovesWalls) : std::nullopt;
}

std::vector<FixedWall> fixed_walls(const model::Document& doc, const script::AuthoredGraph& graph, std::span<const ActorId> hosts) {
    std::vector<FixedWall> out;
    const auto add = [&out](const std::optional<FixedWall>& found) {
        if (!found) return;
        const auto known = std::ranges::find(out, found->object, &FixedWall::object);
        if (known == out.end()) out.push_back(*found);
        else known->moves |= found->moves;
    };
    std::unordered_map<ActorId, u32> moved;   // by the step
    for (const script::GraphNode& node : graph.nodes) {
        const u32 use = wall_use_of(graph, node);
        if (use == 0 || !led_to(graph, node.id)) continue;
        const auto look = [&](std::optional<ActorId> host) {
            const model::Actor* object = object_of(doc, graph, node, host);
            if (object == nullptr) return;
            add(fixed_wall(doc, *object, graph, node.id, use == script::kMovesWalls));
            if (use == script::kMovesWalls) moved.try_emplace(object->id, node.id);
        };
        if (hosts.empty()) look(std::nullopt);
        for (const ActorId host : hosts) look(host);
    }
    if (moved.empty()) return out;

    std::unordered_map<ActorId, ActorId> parents;
    for (const model::Actor& actor : doc.actors)
        if (actor.parent) parents.emplace(actor.id, *actor.parent);
    for (const model::Actor& actor : doc.actors) {
        int depth = 0;
        for (auto above = parents.find(actor.id); above != parents.end() && depth < 64; above = parents.find(above->second), ++depth) {
            const auto step = moved.find(above->second);
            if (step == moved.end()) continue;
            add(fixed_wall(doc, actor, graph, step->second, true));
            break;
        }
    }
    return out;
}

Status let_scripts_move(EditorController& c, std::span<const ActorId> objects) {
    const std::string label = objects.size() == 1 ? "Let scripts move it" : "Let scripts move them";
    BatchScope        batch(c, label, false);
    Status            done;
    for (const ActorId object : objects) {
        const Status one = c.make_movable(object, label);
        if (!one.ok()) return one;
        for (const Diagnostic& d : one.diagnostics()) done.add(d);
    }
    batch.commit();
    return done;
}

std::string fixed_wall_text(std::string_view who) {
    return "Your script opens or moves " + std::string(who) + ", but it is fixed scenery: it won't move in the game, and its wall stays solid.";
}

}  // namespace echo::ui
