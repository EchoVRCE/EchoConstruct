// MCP_DESIGN 7.1: the core object ops (create with the copy_of source, transform, delete, select). Every write
// goes through a public EditorController method (I1), so it lands in the open BatchScope's undo step.

#include <cmath>
#include <unordered_map>
#include <unordered_set>

#include <echo/document-model/scene_lights.hpp>
#include <ui/controller.hpp>
#include "collision_entities.hpp"
#include "copies.hpp"
#include "op_registry.hpp"

#include "agent/row_source.hpp"

namespace echo::agent {
namespace {

constexpr double kDegToRad = 3.14159265358979323846 / 180.0;
constexpr std::size_t kDeleteWithoutConfirm = 5;   // m8: a larger delete needs confirm:true

std::optional<Vec3> vec3_of(const Json& j) {
    if (!j.is_array() || j.size() != 3) return std::nullopt;
    for (const Json& v : j.items()) {
        if (!v.is_number()) return std::nullopt;
    }
    return Vec3{static_cast<f32>(j[std::size_t{0}].as_number()), static_cast<f32>(j[1].as_number()), static_cast<f32>(j[2].as_number())};
}

// transform's scale and scale_by: a number is the same on every axis.
std::optional<Vec3> scale_of(const Json& j) {
    if (!j.is_number()) return vec3_of(j);
    const f32 s = static_cast<f32>(j.as_number());
    return Vec3{s, s, s};
}

Quat yaw_quat(double degrees) {
    const double half = degrees * kDegToRad * 0.5;
    return Quat{0.f, static_cast<f32>(std::sin(half)), 0.f, static_cast<f32>(std::cos(half))};
}

Quat multiply(const Quat& a, const Quat& b) {
    return Quat{a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y, a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
                a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w, a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z};
}

Vec3 rotate(const Quat& q, const Vec3& v) {
    const Quat r = multiply(multiply(q, Quat{v.x, v.y, v.z, 0.f}), Quat{-q.x, -q.y, -q.z, q.w});
    return {r.x, r.y, r.z};
}

// transform's turn: a number is degrees about +Y; {axis:[x,y,z]|"x"|"y"|"z", deg} is any axis.
std::optional<Quat> turn_quat(const Json& turn) {
    if (turn.is_number()) return yaw_quat(turn.as_number());
    if (!turn.is_object() || !turn["deg"].is_number()) return std::nullopt;
    std::optional<Vec3> axis = turn["axis"].is_null() ? std::optional<Vec3>(Vec3{0, 1, 0}) : vec3_of(turn["axis"]);
    if (turn["axis"].is_string()) {
        const std::string& name = turn["axis"].as_string();
        axis = name == "x" ? std::optional<Vec3>(Vec3{1, 0, 0}) : name == "y" ? std::optional<Vec3>(Vec3{0, 1, 0}) : name == "z" ? std::optional<Vec3>(Vec3{0, 0, 1}) : std::nullopt;
    }
    if (!axis) return std::nullopt;
    const double len = std::sqrt(double(axis->x) * axis->x + double(axis->y) * axis->y + double(axis->z) * axis->z);
    if (len < 1e-9) return std::nullopt;
    const double half = turn["deg"].as_number() * kDegToRad * 0.5, s = std::sin(half) / len;
    return Quat{static_cast<f32>(axis->x * s), static_cast<f32>(axis->y * s), static_cast<f32>(axis->z * s), static_cast<f32>(std::cos(half))};
}

// About a pivot the position turns too, so a group keeps its layout; without one each object turns in place.
void turn_about(Trs& t, const Quat& q, const std::optional<Vec3>& pivot) {
    if (pivot) {
        const Vec3 offset = rotate(q, Vec3{t.pos.x - pivot->x, t.pos.y - pivot->y, t.pos.z - pivot->z});
        t.pos = {pivot->x + offset.x, pivot->y + offset.y, pivot->z + offset.z};
    }
    t.rot = multiply(q, t.rot);
}


// What a delete of `roots` removes, children included (m8 counts these, not the named targets).
std::size_t with_descendants(const model::Document& doc, std::span<const ActorId> roots) {
    std::unordered_set<u32> doomed;
    for (ActorId id : roots) doomed.insert(static_cast<u32>(id));
    for (bool grew = true; grew;) {
        grew = false;
        for (const model::Actor& a : doc.actors) {
            if (a.parent && doomed.contains(static_cast<u32>(*a.parent)) && doomed.insert(static_cast<u32>(a.id)).second) grew = true;
        }
    }
    return doomed.size();
}

// Lights are not actors: "l:<n>" handles go to the light calls, everything else resolves as objects.
struct SplitTargets {
    Json                 objects;
    std::vector<LightId> lights;
    std::vector<std::string> light_handles;
};

const model::SceneLight* light_of(const model::Document& doc, LightId id) {
    for (const model::SceneLight& light : doc.lights) {
        if (light.id == id) return &light;
    }
    return nullptr;
}

Result<SplitTargets> split_lights(const OpContext& ctx, const Json& ids, std::string_view op) {
    SplitTargets out;
    const auto take = [&](const std::string& handle) -> bool {
        for (const model::SceneLight& light : ctx.shell.document().lights) {
            if (light_handle(light.id) != handle) continue;
            out.lights.push_back(light.id);
            out.light_handles.push_back(handle);
            return true;
        }
        return false;
    };
    const auto unknown = [&](const std::string& handle) {
        return Result<SplitTargets>(std::vector<Diagnostic>{agent_error("E_TARGET_UNKNOWN", std::string(op) + ": no light \"" + handle + "\" in the open level")});
    };
    if (ids.is_string() && handle_kind(ids.as_string()) == HandleKind::Light) {
        if (!take(ids.as_string())) return unknown(ids.as_string());
        return out;
    }
    if (!ids.is_array()) {
        out.objects = ids;
        return out;
    }
    out.objects = Json::array();
    for (const Json& id : ids.items()) {
        if (!id.is_string() || handle_kind(id.as_string()) != HandleKind::Light) {
            out.objects.push(id);
        } else if (!take(id.as_string())) {
            return unknown(id.as_string());
        }
    }
    return out;
}

bool has_objects(const Json& objects) { return !objects.is_null() && !(objects.is_array() && objects.size() == 0); }

std::unordered_map<u64, std::string> handles_by_key(const ui::EditorController& c) {
    std::unordered_map<u64, std::string> out;
    out.reserve(c.document().actors.size());
    for (const model::Actor& a : c.document().actors) out.emplace(handle_key(a), handle_of(a));
    return out;
}

Result<OpResult> run_create(OpContext& ctx, const Json& args) {
    const Json& from = args["from"];
    if (!from.is_object() || from.size() != 1) return failed("E_ARGS", "create: `from` is an object with exactly one key");
    const std::string& key = from.keys().front();
    if (key == "copy_of") {
        if (std::optional<Result<OpResult>> nodes = copy_graph_nodes(ctx, from[key], args["at"])) return std::move(*nodes);
    }
    if (!args["visible_at_start"].is_null() && !args["visible_at_start"].is_bool()) return failed("E_ARGS", "create: visible_at_start is true or false");
    const std::optional<Vec3> at = vec3_of(args["at"]);
    // A canvas element's place is its rect on the screen; a settings-file copy has no place.
    const bool placed_in_world = key != "canvas_element" && key != "settings_copy";
    if (!at && placed_in_world) return failed("E_ARGS", "create: `at` is [x,y,z] in metres");
    Trs pose;
    if (at) pose.pos = *at;
    if (args["yaw"].is_number()) pose.rot = yaw_quat(args["yaw"].as_number());
    const std::string agent_key = args["key"].is_string() ? args["key"].as_string() : std::string();
    if (!agent_key.empty() && handle_of_key(ctx, agent_key)) {
        if (args["if_exists"].as_string() != "update") {
            return failed("E_KEY_EXISTS", "create: key " + agent_key + " already names a live object; pass if_exists:\"update\" to move it instead");
        }
        Json move = Json::object();
        move.set("id", "key:" + agent_key);
        move.set("pos", args["at"]);
        if (args["yaw"].is_number()) move.set("yaw", args["yaw"]);
        return find_op("pose")->run(ctx, move);
    }
    for (const CreateSource& source : create_sources()) {
        if (source.key != key) continue;
        Result<OpResult> made = source.run(ctx, from[key], pose);
        if (made.ok() && args["visible_at_start"].as_bool()) {
            std::vector<std::string> objects;
            for (const auto& added : made.value().added)
                if (std::optional<std::string> handle = object_handle(added)) objects.push_back(std::move(*handle));
            made = settle(ctx.shell.show_at_level_start(actors_of(ctx.shell, objects)), std::move(made.value()));
        }
        if (made.ok() && !agent_key.empty() && !made.value().added.empty()) {
            if (std::optional<std::string> handle = object_handle(made.value().added.front())) bind_key(ctx, agent_key, std::move(*handle));
        }
        return made;
    }
    std::string known;
    for (const CreateSource& source : create_sources()) known += (known.empty() ? "" : ", ") + source.key;
    return failed("E_NOT_IN_CATALOG", "create: no source \"" + key + "\"; the registered sources are " + known);
}

}  // namespace

Result<CopiesMade> make_copies(OpContext& ctx, std::span<const ActorId> objects, const std::vector<std::vector<Trs>>& rounds) {
    std::vector<ui::EditorController::CopySet> sets;
    for (const std::vector<Trs>& places : rounds) sets.push_back({.objects = {objects.begin(), objects.end()}, .object_places = places});
    const Result<std::vector<ui::EditorController::ObjectCopies>> made = ctx.shell.copy_objects(sets, "Copy");
    if (!made.ok()) return std::vector<Diagnostic>(made.diagnostics().begin(), made.diagnostics().end());
    CopiesMade out;
    const auto handle = [&](ActorId id) { return handle_of(*model::find_actor(ctx.shell.document(), id)); };
    for (const ui::EditorController::ObjectCopies& set : made.value()) {
        std::vector<std::string>& roots = out.roots.emplace_back();
        std::vector<std::string>  parts;
        for (const ActorId object : objects) {
            const auto at = std::ranges::find(set.originals, object);
            roots.push_back(handle(set.actors[static_cast<std::size_t>(at - set.originals.begin())]));
        }
        for (std::size_t i = 0; i < set.actors.size(); ++i) {
            if (std::ranges::find(objects, set.originals[i]) == objects.end()) parts.push_back(handle(set.actors[i]));
        }
        out.result.added.insert(out.result.added.end(), roots.begin(), roots.end());
        out.result.added.insert(out.result.added.end(), parts.begin(), parts.end());
    }
    Result<OpResult> settled = settle(Status(std::vector<Diagnostic>(made.diagnostics().begin(), made.diagnostics().end())), std::move(out.result));
    if (!settled.ok()) return std::vector<Diagnostic>(settled.diagnostics().begin(), settled.diagnostics().end());
    out.result = std::move(settled.value());
    return out;
}

namespace {

Result<OpResult> run_copy_of(OpContext& ctx, const Json& target, const Trs& at) {
    if (target.is_string() && handle_kind(target.as_string()) == HandleKind::Light) {
        Result<SplitTargets> light = split_lights(ctx, target, "copy_of");
        if (!light.ok()) return failed_from(light);
        const model::SceneLight* original = light_of(ctx.shell.document(), light.value().lights.front());
        const Result<Trs> world = model::light_world_pose(ctx.shell.document(), *original);
        Trs pose = world.has_value() ? world.value() : at;
        pose.pos = at.pos;
        pose.rot = multiply(at.rot, pose.rot);
        const ui::EditorController::CopySet set{.lights = light.value().lights, .light_places = {pose}};
        const Result<std::vector<ui::EditorController::ObjectCopies>> made = ctx.shell.copy_objects(std::span(&set, 1), "Copy light");
        if (!made.ok()) return failed_from(made);
        const model::SceneLight* copy = light_of(ctx.shell.document(), made.value().front().lights.front());
        if (copy == nullptr) return failed("E_NOTHING_CREATED", "copy_of produced no light");
        OpResult result;
        const std::string handle = light_handle(copy->id);
        result.added.push_back(handle);
        result.value_json = "{\"light\":\"" + handle + "\",\"name\":" + Json(copy->name).dump() + "}";
        return settle(Status(std::vector<Diagnostic>(made.diagnostics().begin(), made.diagnostics().end())), std::move(result));
    }
    Result<std::vector<std::string>> resolved = resolve_targets(ctx, target, 1);
    if (!resolved.ok()) return failed_from(resolved);
    if (resolved.value().size() != 1) return failed("E_ARGS", "copy_of names exactly one object");
    const std::vector<ActorId> sources = actors_of(ctx.shell, resolved.value());
    if (sources.empty()) return failed("E_TARGET_UNKNOWN", "copy_of names no object in the open level");
    Trs to = model::find_actor(ctx.shell.document(), sources.front())->transform;
    to.pos = at.pos;
    to.rot = multiply(at.rot, to.rot);
    Result<CopiesMade> made = make_copies(ctx, std::span(sources.data(), 1), {{to}});
    if (!made.ok()) return failed_from(made);
    return std::move(made.value().result);
}

Result<OpResult> run_transform(OpContext& ctx, const Json& args) {
    Result<SplitTargets> split = split_lights(ctx, targets_of(args), "transform");
    if (!split.ok()) return failed_from(split);
    const std::vector<LightId>& lights = split.value().lights;
    Result<std::vector<std::string>> targets = has_objects(split.value().objects) || lights.empty() ? resolve_targets(ctx, split.value().objects)
                                                                                                     : Result<std::vector<std::string>>(std::vector<std::string>{});
    if (!targets.ok()) return failed_from(targets);
    const Result<std::vector<ActorId>> live = live_actors(ctx, targets.value());
    if (!live.ok()) return failed_from(live);
    const std::vector<ActorId>& ids = live.value();
    const std::optional<Vec3> pos = vec3_of(args["pos"]);
    const std::optional<Vec3> move = vec3_of(args["move"]);
    if (pos && ids.size() + lights.size() > 1) return failed("E_ARGS", "transform: `pos` moves one object; use `move` for several");
    if (!lights.empty() && (args.find("scale") != nullptr || args.find("scale_by") != nullptr)) {
        return failed("E_ARGS", "transform: a light has no scale; set its range with set_fields");
    }
    const std::optional<Vec3> scale = scale_of(args["scale"]);
    const std::optional<Vec3> scale_by = scale_of(args["scale_by"]);
    if (scale && scale_by) return failed("E_ARGS", "transform: give scale (absolute) or scale_by (a multiplier), not both");
    if (scale_by && (scale_by->x == 0.f || scale_by->y == 0.f || scale_by->z == 0.f)) return failed("E_ARGS", "transform: scale_by cannot be 0");
    if (!pos && !move && !scale && !scale_by && !args["yaw"].is_number() && args["turn"].is_null()) {
        return failed("E_ARGS", "transform: give pos, move, yaw, turn, scale or scale_by");
    }
    std::optional<Quat> turn;
    if (!args["turn"].is_null()) {
        turn = turn_quat(args["turn"]);
        if (!turn) return failed("E_ARGS", "transform: turn is degrees about +Y, or {axis:[x,y,z]|\"x\"|\"y\"|\"z\", deg}");
    }
    ui::EditorController& c = ctx.shell;
    std::optional<Vec3> pivot;
    if (const Json& p = args["pivot"]; !p.is_null()) {
        if (!turn && !scale && !scale_by) return failed("E_ARGS", "transform: pivot goes with turn, scale or scale_by");
        if (p.is_string() && p.as_string() == "origin") {
            // each object about its own origin, the same as no pivot
        } else if (p.is_string() && (p.as_string() == "center" || p.as_string() == "centroid")) {
            Vec3 sum{};
            std::size_t n = 0;
            for (ActorId id : ids)
                if (const model::Actor* a = model::find_actor(c.document(), id)) sum = {sum.x + a->transform.pos.x, sum.y + a->transform.pos.y, sum.z + a->transform.pos.z}, ++n;
            for (const LightId l : lights) {
                const model::SceneLight* light = light_of(c.document(), l);
                const Result<Trs> world = light ? model::light_world_pose(c.document(), *light) : Result<Trs>(Trs{});
                if (light && world.has_value()) sum = {sum.x + world.value().pos.x, sum.y + world.value().pos.y, sum.z + world.value().pos.z}, ++n;
            }
            if (n > 0) pivot = Vec3{sum.x / n, sum.y / n, sum.z / n};
        } else {
            pivot = vec3_of(p);
            if (!pivot) return failed("E_ARGS", "transform: pivot is [x,y,z], \"center\" (the mean of the objects' positions) or \"origin\" (each object's own)");
        }
    }
    std::vector<Trs> poses;
    poses.reserve(ids.size());
    for (ActorId id : ids) {
        const model::Actor* actor = model::find_actor(c.document(), id);
        if (actor == nullptr) return failed("E_TARGET_GONE", "transform: a target was deleted earlier in this batch");
        Trs t = actor->transform;
        if (pos) t.pos = *pos;
        if (move) t.pos = {t.pos.x + move->x, t.pos.y + move->y, t.pos.z + move->z};
        if (args["yaw"].is_number()) t.rot = yaw_quat(args["yaw"].as_number());
        if (turn) turn_about(t, *turn, pivot);
        const Vec3 before = t.scale;
        if (scale) t.scale = *scale;
        if (scale_by) t.scale = {t.scale.x * scale_by->x, t.scale.y * scale_by->y, t.scale.z * scale_by->z};
        if (pivot && (scale || scale_by)) {
            const Vec3 ratio = scale_by ? *scale_by : Vec3{t.scale.x / before.x, t.scale.y / before.y, t.scale.z / before.z};
            const f32 tolerance = 1e-5f * std::fabs(ratio.x);
            if (!std::isfinite(ratio.x) || !(std::fabs(ratio.x - ratio.y) <= tolerance) || !(std::fabs(ratio.x - ratio.z) <= tolerance)) {
                return failed("E_ARGS", "transform: about a pivot the scale change must be the same on x, y and z (from a non-zero scale)");
            }
            t.pos = {pivot->x + (t.pos.x - pivot->x) * ratio.x, pivot->y + (t.pos.y - pivot->y) * ratio.x, pivot->z + (t.pos.z - pivot->z) * ratio.x};
        }
        poses.push_back(t);
    }
    OpResult result;
    result.changed.assign(targets.value().begin(), targets.value().end());
    result.resolved = static_cast<u32>(ids.size() + lights.size());
    // As a gizmo drag does, the children of a target that are not targets themselves follow its change.
    std::vector<ActorId> movers(ids.begin(), ids.end());
    std::unordered_map<u32, std::size_t> root_of;
    for (std::size_t i = 0; i < ids.size(); ++i) root_of.emplace(static_cast<u32>(ids[i]), i);
    for (bool grew = true; grew;) {
        grew = false;
        for (const model::Actor& a : c.document().actors) {
            if (!a.parent || root_of.contains(static_cast<u32>(a.id))) continue;
            const auto parent = root_of.find(static_cast<u32>(*a.parent));
            if (parent == root_of.end()) continue;
            const std::size_t root = parent->second;
            root_of.emplace(static_cast<u32>(a.id), root);
            movers.push_back(a.id);
            poses.push_back(ui::follow_transform(model::find_actor(c.document(), ids[root])->transform, poses[root], a.transform));
            result.changed.push_back(handle_of(a));
            grew = true;
        }
    }
    Status status = ids.empty() ? Status{} : c.move_actors(movers, poses);
    for (std::size_t i = 0; i < lights.size() && status.ok(); ++i) {
        const model::SceneLight* light = light_of(c.document(), lights[i]);
        if (light == nullptr) return failed("E_TARGET_GONE", "transform: a light was deleted earlier in this batch");
        const Result<Trs> world = model::light_world_pose(c.document(), *light);
        if (!world.has_value()) return failed_from(world);
        Trs t = world.value();
        if (pos) t.pos = *pos;
        if (move) t.pos = {t.pos.x + move->x, t.pos.y + move->y, t.pos.z + move->z};
        if (args["yaw"].is_number()) t.rot = yaw_quat(args["yaw"].as_number());
        if (turn) turn_about(t, *turn, pivot);
        const Status moved = c.set_light_pose(lights[i], t);
        for (const Diagnostic& d : moved.diagnostics()) status.add(d);
        result.changed.push_back(split.value().light_handles[i]);
    }
    return settle(status, std::move(result));
}

Result<OpResult> run_delete(OpContext& ctx, const Json& args) {
    if (std::optional<Result<OpResult>> comments = delete_graph_comments(ctx, targets_of(args))) return std::move(*comments);
    if (std::optional<Result<OpResult>> rulers = delete_rulers(ctx, targets_of(args))) return std::move(*rulers);
    if (std::optional<Result<OpResult>> pieces = delete_collision_pieces(ctx, targets_of(args), args["confirm"].as_bool())) return std::move(*pieces);
    Result<SplitTargets> split = split_lights(ctx, targets_of(args), "delete");
    if (!split.ok()) return failed_from(split);
    if (!split.value().lights.empty()) {
        if (has_objects(split.value().objects)) return failed("E_ARGS", "delete: delete lights and objects in separate ops");
        if (split.value().lights.size() > kDeleteWithoutConfirm && !args["confirm"].as_bool()) {
            return failed("E_CONFIRM_REQUIRED", "delete: " + std::to_string(split.value().lights.size()) + " lights; pass confirm:true to delete more than " +
                                                    std::to_string(kDeleteWithoutConfirm));
        }
        OpResult result;
        result.removed.assign(split.value().light_handles.begin(), split.value().light_handles.end());
        result.resolved = static_cast<u32>(split.value().lights.size());
        return settle(ctx.shell.delete_lights(split.value().lights), std::move(result));
    }
    Result<std::vector<std::string>> targets = resolve_targets(ctx, targets_of(args));
    if (!targets.ok()) return failed_from(targets);
    const Result<std::vector<ActorId>> live = live_actors(ctx, targets.value());
    if (!live.ok()) return failed_from(live);
    const std::vector<ActorId>& ids = live.value();
    const std::size_t doomed = with_descendants(ctx.shell.document(), ids);
    if (doomed > kDeleteWithoutConfirm && !args["confirm"].as_bool()) {
        return failed("E_CONFIRM_REQUIRED", "delete: " + std::to_string(doomed) + " objects with their children; pass confirm:true to delete more than " +
                                                std::to_string(kDeleteWithoutConfirm));
    }
    std::unordered_map<u64, std::string> gone = handles_by_key(ctx.shell);
    const Status status = ctx.shell.delete_actors(ids);
    for (const model::Actor& a : ctx.shell.document().actors) gone.erase(handle_key(a));
    OpResult result;
    std::vector<std::string> removed;
    removed.reserve(gone.size());
    for (auto& [key, handle] : gone) removed.push_back(std::move(handle));
    std::sort(removed.begin(), removed.end());
    result.removed.assign(std::make_move_iterator(removed.begin()), std::make_move_iterator(removed.end()));
    result.resolved = static_cast<u32>(ids.size());
    return settle(status, std::move(result));
}

Result<OpResult> run_reparent(OpContext& ctx, const Json& args) {
    Result<std::vector<std::string>> targets = resolve_targets(ctx, targets_of(args));
    if (!targets.ok()) return failed_from(targets);
    const Result<std::vector<ActorId>> live = live_actors(ctx, targets.value());
    if (!live.ok()) return failed_from(live);
    if (!args.find("parent")) return failed("E_ARGS", "reparent: `parent` names one object, or null to make the targets top-level");
    Result<std::vector<std::string>> parent = args["parent"].is_null() ? Result<std::vector<std::string>>(std::vector<std::string>{"top level"})
                                                                       : resolve_targets(ctx, args["parent"], 1);
    if (!parent.ok()) return failed_from(parent);
    if (parent.value().size() != 1) return failed("E_ARGS", "reparent: `parent` names exactly one object, or null");
    ActorId new_parent{};
    if (!args["parent"].is_null()) {
        const Result<std::vector<ActorId>> parent_id = live_actors(ctx, parent.value());
        if (!parent_id.ok()) return failed_from(parent_id);
        new_parent = parent_id.value().front();
    }
    const std::unordered_set<u32> moving = [&] {
        std::unordered_set<u32> s;
        for (ActorId id : live.value()) s.insert(static_cast<u32>(id));
        return s;
    }();
    for (std::optional<ActorId> at = new_parent; at && !g_mutant_reparent_cycles;) {
        if (moving.contains(static_cast<u32>(*at))) {
            return failed("E_REPARENT_CYCLE", "reparent: " + parent.value().front() + " is one of the targets or sits under one");
        }
        const model::Actor* a = model::find_actor(ctx.shell.document(), *at);
        at = a ? a->parent : std::nullopt;
    }
    OpResult             result;
    std::vector<ActorId> moved;
    for (std::size_t i = 0; i < live.value().size(); ++i) {
        const model::Actor* a = model::find_actor(ctx.shell.document(), live.value()[i]);
        if (a != nullptr && a->parent.value_or(ActorId{}) == new_parent) continue;
        moved.push_back(live.value()[i]);
        result.changed.push_back(targets.value()[i]);
    }
    result.resolved = static_cast<u32>(live.value().size());
    if (moved.size() < live.value().size()) result.warnings.push_back("reparent: " + std::to_string(live.value().size() - moved.size()) + " target(s) already sat there");
    if (moved.empty()) return result;
    return settle(ctx.shell.reparent(moved, new_parent), std::move(result));
}

Result<OpResult> run_select(OpContext& ctx, const Json& args) {
    Result<std::vector<std::string>> targets = resolve_targets(ctx, targets_of(args));
    if (!targets.ok()) return failed_from(targets);
    const Result<std::vector<ActorId>> live = live_actors(ctx, targets.value());
    if (!live.ok()) return failed_from(live);
    ctx.shell.select(live.value(), ui::SelectMode::Replace);
    ctx.scope.keep_selection();
    OpResult result;
    result.resolved = static_cast<u32>(targets.value().size());
    return result;
}

const bool registered = [] {
    OpDef create;
    create.name      = "create";
    create.signature = "create {from:{<source>:...}, at:[x,y,z], yaw?, visible_at_start?, key?, if_exists?:\"update\", as?}";
    create.summary   = "Places a new object from one source; a copy keeps its rotation and parts, and yaw (degrees) turns it about +Y. "
                       "visible_at_start:true switches the new object on where its original starts hidden; a script can still hide it later.";
    create.examples  = {R"({"op":"create","from":{"copy_of":"<handle>"},"at":[4,0,2],"as":"$c"})"};
    create.run       = run_create;
    register_op(std::move(create));

    OpDef transform;
    transform.name      = "transform";
    transform.signature = "transform {id|ids, pos?|move?, yaw?|turn?:deg|{axis, deg}, scale?|scale_by?:n|[x,y,z], pivot?:[x,y,z]|\"center\"|\"origin\"}";
    transform.summary   = "Sets world position (one object), moves by a delta, sets yaw, turns (degrees about +Y, or {axis, deg}), sets the scale "
                          "(scale is absolute, scale_by multiplies the current one). With a pivot ([x,y,z] or \"center\"), turn and an even scale change "
                          "also move positions about it so a group keeps its layout; without one (or \"origin\") each object turns and "
                          "scales in place. Children "
                          "that are not targets follow their parent, and an object's volume shapes follow its scale.";
    transform.examples  = {R"({"op":"transform","ids":"$row.added","move":[0,0,2]})",
                           R"({"op":"transform","ids":["<handle>","<handle 2>","<handle 3>"],"turn":{"axis":"y","deg":120},"pivot":[0,0,0]})",
                           R"({"op":"transform","ids":["<handle>","<handle 2>"],"scale_by":2,"pivot":"centroid"})"};
    transform.run       = run_transform;
    register_op(std::move(transform));

    OpDef remove;
    remove.name      = "delete";
    remove.signature = "delete {id|ids, confirm?}";
    remove.summary   = "Deletes objects, lights or collision pieces (col:<n> from find, many in one undo step); more than 5 need confirm:true.";
    remove.examples  = {R"({"op":"delete","ids":{"where":{"name":"crate_*"},"max":20},"confirm":true})"};
    remove.deletes   = true;
    remove.run       = run_delete;
    register_op(std::move(remove));

    OpDef reparent;
    reparent.name      = "reparent";
    reparent.signature = "reparent {id|ids, parent}";
    reparent.summary   = "Makes the targets children of one object (engine parenting); a parent under a target refuses.";
    reparent.examples  = {R"({"op":"reparent","ids":"$row.added","parent":"$c1"})"};
    reparent.run       = run_reparent;
    register_op(std::move(reparent));

    OpDef select;
    select.name      = "select";
    select.signature = "select {id|ids}";
    select.summary   = "Selects the targets in the editor once the batch commits.";
    select.undoable  = false;
    select.run       = run_select;
    register_op(std::move(select));

    CreateSource copy_of;
    copy_of.key       = "copy_of";
    copy_of.signature = "copy_of: <one target> | <graph node id or ids>";
    copy_of.summary   = "A copy of an object in this level, with its children; or of graph nodes (\"n:<graph>/<n>\") with the wires among "
                        "them, as the Script page's Duplicate (`at`: the copy's top-left [x,y] on the canvas, optional).";
    copy_of.run       = run_copy_of;
    register_create_source(std::move(copy_of));
    return true;
}();

}  // namespace
}  // namespace echo::agent
