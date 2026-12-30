#include <ui/move_edit.hpp>

#include <cmath>
#include <unordered_map>
#include <unordered_set>

#include <echo/document-model/scene_lights.hpp>
#include <ui/session.hpp>
#include <ui/views.hpp>

namespace echo::ui {
namespace {

class Shared {
public:
    explicit Shared(SharedPose::Axes& out) : out_(out) {}
    void add(const Vec3& v, bool first) {
        const double values[] = {v.x, v.y, v.z};
        for (std::size_t axis = 0; axis < 3; ++axis) {
            if (first) out_[axis] = values[axis];
            else if (out_[axis] && std::abs(*out_[axis] - values[axis]) > 1e-4) out_[axis].reset();
        }
    }

private:
    SharedPose::Axes& out_;
};

std::unordered_map<u32, const model::SceneLight*> lights_by_id(const model::Document& doc) {
    std::unordered_map<u32, const model::SceneLight*> out;
    out.reserve(doc.lights.size());
    for (const model::SceneLight& light : doc.lights) out.emplace(static_cast<u32>(light.id), &light);
    return out;
}

bool same(const Trs& a, const Trs& b) {
    return a.pos.x == b.pos.x && a.pos.y == b.pos.y && a.pos.z == b.pos.z && a.rot.x == b.rot.x && a.rot.y == b.rot.y
        && a.rot.z == b.rot.z && a.rot.w == b.rot.w;
}

}  // namespace

SharedPose shared_pose(EditorController& controller, std::span<const ActorId> actors, std::span<const LightId> lights) {
    std::vector<Trs> poses;
    poses.reserve(actors.size() + lights.size());
    for (const ActorId id : actors) {
        if (const model::Actor* actor = controller.session().commands().editor().actor(id)) poses.push_back(actor->transform);
    }
    if (lights.empty()) return shared_pose(poses, !actors.empty());
    const auto by_id = lights_by_id(controller.document());
    for (const LightId id : lights) {
        const auto found = by_id.find(static_cast<u32>(id));
        if (found == by_id.end()) continue;
        const Result<Trs> world = model::light_world_pose(controller.document(), *found->second);
        if (world.has_value()) poses.push_back(world.value());
    }
    return shared_pose(poses, false);
}

SharedPose shared_pose(std::span<const Trs> poses, bool has_scale) {
    SharedPose pose;
    pose.has_scale = has_scale;
    Shared position(pose.position), rotation(pose.rotation), scale(pose.scale);
    bool   first = true;
    for (const Trs& at : poses) {
        position.add(at.pos, first);
        rotation.add(euler_degrees_of(at.rot), first);
        scale.add(at.scale, first);
        first = false;
    }
    return pose;
}

bool MoveEdit::begin() {
    // Copies: starting a preview may tell listeners that look at the selection.
    const Selection&           selection = controller_.selection();
    const std::vector<ActorId> actors(selection.actors().begin(), selection.actors().end());
    const std::vector<LightId> lights(selection.lights().begin(), selection.lights().end());
    return begin(actors, lights);
}

bool MoveEdit::begin(std::span<const ActorId> actors, std::span<const LightId> lights) {
    cancel();
    if (controller_.edit_locked() || !controller_.session().is_open()) return false;
    const ActorVisibility& locked = controller_.visibility();
    std::vector<ActorId>   movable;
    movable.reserve(actors.size());
    for (const ActorId id : actors) {
        if (!locked.locked.contains(static_cast<u32>(id))) movable.push_back(id);
    }
    controller_.begin_transform_preview(movable);
    for (const ActorId id : controller_.preview_roots()) {
        if (const model::Actor* actor = controller_.session().commands().editor().actor(id)) roots_.emplace_back(id, actor->transform);
    }
    if (!lights.empty()) {
        const model::Document& doc = controller_.document();
        const auto             by_id = lights_by_id(doc);
        for (const LightId id : lights) {
            const auto found = by_id.find(static_cast<u32>(id));
            if (found == by_id.end() || locked.locked_lights.contains(static_cast<u32>(id))) continue;
            const model::SceneLight& light = *found->second;
            if (light.attached_to && controller_.previewing(*light.attached_to)) continue;
            const Result<Trs> world = model::light_world_pose(doc, light);
            if (world.has_value()) lights_.push_back({id, world.value(), world.value()});
        }
    }
    active_ = !roots_.empty() || !lights_.empty();
    return active_;
}

void MoveEdit::offset(Vec3 by) {
    change([by](const Trs& start) {
        Trs at = start;
        at.pos = {start.pos.x + by.x, start.pos.y + by.y, start.pos.z + by.z};
        return at;
    });
}

void MoveEdit::change(const std::function<Trs(const Trs&)>& next) {
    if (!active_) return;
    for (const auto& [id, start] : roots_) controller_.preview_transform(id, next(start));
    for (MovedLight& light : lights_) {
        light.now = next(light.start);
        light.now.scale = light.start.scale;
        controller_.preview_light_pose(light.id, light.now);
    }
}

Status MoveEdit::commit() {
    if (!active_) return {};
    std::vector<std::pair<LightId, Trs>> moved;
    for (const MovedLight& light : lights_) {
        if (!same(light.start, light.now)) moved.emplace_back(light.id, light.now);
    }
    active_ = false;
    roots_.clear();
    lights_.clear();
    return controller_.commit_transform(moved);
}

void MoveEdit::cancel() {
    if (!active_) return;
    controller_.cancel_transform_preview();
    for (const MovedLight& light : lights_) controller_.preview_light_pose(light.id, light.start);
    active_ = false;
    roots_.clear();
    lights_.clear();
}

}  // namespace echo::ui
