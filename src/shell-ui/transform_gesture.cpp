#include <ui/transform_gesture.hpp>

#include <algorithm>
#include <cmath>

#include <echo/renderer/affine.hpp>

namespace echo::ui {

namespace {

// Below this a scale axis is degenerate and the gizmo's matrix cannot give a rotation back.
constexpr f32 kMinScale = 1e-8f;

// Rotation matrix acting on column vectors to a unit quaternion (Shepperd's method); the inverse of
// the quaternion-to-matrix step in render::affine_from_trs.
Quat quat_from_rotation(const f32 r[3][3]) noexcept {
    Quat       q;
    const f32  trace = r[0][0] + r[1][1] + r[2][2];
    if (trace > 0.f) {
        const f32 s = std::sqrt(trace + 1.f) * 2.f;
        q = {(r[2][1] - r[1][2]) / s, (r[0][2] - r[2][0]) / s, (r[1][0] - r[0][1]) / s, 0.25f * s};
    } else if (r[0][0] > r[1][1] && r[0][0] > r[2][2]) {
        const f32 s = std::sqrt(1.f + r[0][0] - r[1][1] - r[2][2]) * 2.f;
        q = {0.25f * s, (r[0][1] + r[1][0]) / s, (r[0][2] + r[2][0]) / s, (r[2][1] - r[1][2]) / s};
    } else if (r[1][1] > r[2][2]) {
        const f32 s = std::sqrt(1.f + r[1][1] - r[0][0] - r[2][2]) * 2.f;
        q = {(r[0][1] + r[1][0]) / s, 0.25f * s, (r[1][2] + r[2][1]) / s, (r[0][2] - r[2][0]) / s};
    } else {
        const f32 s = std::sqrt(1.f + r[2][2] - r[0][0] - r[1][1]) * 2.f;
        q = {(r[0][2] + r[2][0]) / s, (r[1][2] + r[2][1]) / s, 0.25f * s, (r[1][0] - r[0][1]) / s};
    }
    const f32 length = std::sqrt(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w);
    return {q.x / length, q.y / length, q.z / length, q.w / length};
}

Vec3 axis(const GizmoMatrix& m, int column) noexcept {
    return {m[column * 4 + 0], m[column * 4 + 1], m[column * 4 + 2]};
}

}  // namespace

GizmoMatrix gizmo_matrix(const Transform& transform) noexcept {
    const render::Affine a = render::affine_from_trs(transform);
    GizmoMatrix          out{};
    for (int row = 0; row < 3; ++row) {
        for (int col = 0; col < 4; ++col) out[col * 4 + row] = a.m[row * 4 + col];
    }
    out[15] = 1.f;
    return out;
}

GizmoMatrix gizmo_matrix(const render::Mat4& m) noexcept {
    GizmoMatrix out{};
    for (int row = 0; row < 4; ++row) {
        for (int col = 0; col < 4; ++col) out[col * 4 + row] = m.m[row][col];
    }
    return out;
}

Transform transform_from_gizmo(const GizmoMatrix& m, const Transform& start, GizmoTool tool) noexcept {
    Transform out = start;
    const f32 start_scale[3] = {start.scale.x, start.scale.y, start.scale.z};
    switch (tool) {
    case GizmoTool::Move:
        out.pos = {m[12], m[13], m[14]};
        break;
    case GizmoTool::Rotate: {
        f32 r[3][3];
        for (int col = 0; col < 3; ++col) {
            if (std::abs(start_scale[col]) < kMinScale) return start;
            const Vec3 a = axis(m, col);
            r[0][col] = a.x / start_scale[col];
            r[1][col] = a.y / start_scale[col];
            r[2][col] = a.z / start_scale[col];
        }
        Quat q = quat_from_rotation(r);
        if (q.x * start.rot.x + q.y * start.rot.y + q.z * start.rot.z + q.w * start.rot.w < 0.f) {
            q = {-q.x, -q.y, -q.z, -q.w};
        }
        out.rot = q;
        break;
    }
    case GizmoTool::Scale: {
        f32 scale[3];
        for (int col = 0; col < 3; ++col) {
            const Vec3 a = axis(m, col);
            scale[col] = std::copysign(std::sqrt(a.x * a.x + a.y * a.y + a.z * a.z), start_scale[col]);
        }
        out.scale = {scale[0], scale[1], scale[2]};
        break;
    }
    }
    return out;
}

SelectMode click_select_mode(bool ctrl, bool shift) noexcept {
    if (ctrl) return SelectMode::Toggle;
    if (shift) return SelectMode::Add;
    return SelectMode::Replace;
}

std::optional<Transform> actor_transform(const EditorController& c, ActorId id) {
    if (!c.session().is_open()) return std::nullopt;
    const std::vector<model::Actor>& actors = c.document().actors;
    const u32                        index = c.session().hierarchy().index_of(id);
    if (index >= actors.size() || actors[index].id != id) return std::nullopt;
    return actors[index].transform;
}

bool TransformGesture::begin(EditorController& c, std::span<const ActorId> selection, ActorId pivot) {
    cancel(c);
    const std::optional<Transform> pivot_start = actor_transform(c, pivot);
    if (!pivot_start) return false;
    c.begin_transform_preview(selection);
    if (!c.previewing()) return false;

    roots_.clear();
    for (ActorId root : c.preview_roots()) {
        if (const std::optional<Transform> start = actor_transform(c, root)) roots_.emplace_back(root, *start);
    }
    pivot_ = pivot;
    pivot_start_ = *pivot_start;
    pivot_now_ = *pivot_start;
    active_ = true;
    return true;
}

void TransformGesture::update(EditorController& c, const Transform& pivot_now) {
    if (!active_) return;
    // An undo, an open or a Reset mid-drag ends the controller's preview; the drag is over.
    if (!c.previewing()) {
        active_ = false;
        return;
    }
    pivot_now_ = pivot_now;
    for (const auto& [root, start] : roots_) {
        c.preview_transform(root, root == pivot_ ? pivot_now : follow_transform(pivot_start_, pivot_now, start));
    }
}

Status TransformGesture::commit(EditorController& c) {
    if (!active_) return {};
    active_ = false;
    return c.previewing() ? c.commit_transform() : Status{};
}

void TransformGesture::cancel(EditorController& c) {
    if (!active_) return;
    active_ = false;
    if (c.previewing()) c.cancel_transform_preview();
}

std::optional<ActorId> pick_actor(const render::PreviewRenderer& renderer, const render::FlyCamera& camera, f32 x,
                                  f32 y, u32 width, u32 height, const std::function<bool(ActorId)>& skip) {
    const std::optional<render::PickHit> hit = pick_hit(renderer, camera, x, y, width, height, skip);
    return hit ? std::optional<ActorId>(hit->actor) : std::nullopt;
}

std::optional<SceneObjectRef> part_of_placement(const render::SceneData& scene, u32 placement) {
    if (placement >= scene.placement_component.size() || placement >= scene.placement_actor.size()) return std::nullopt;
    const u32 row = scene.placement_component[placement];
    const u32 actor = scene.placement_actor[placement];
    if (row == render::SceneData::kNoComponent || actor >= scene.actor_ids.size()) return std::nullopt;
    return SceneObjectRef{SceneObjectRef::Type::StaticStrip, row, static_cast<u64>(scene.actor_ids[actor])};
}

std::optional<render::PickHit> pick_hit(const render::PreviewRenderer& renderer, const render::FlyCamera& camera,
                                        f32 x, f32 y, u32 width, u32 height, const std::function<bool(ActorId)>& skip) {
    if (width == 0 || height == 0) return std::nullopt;
    constexpr int kMaxSkipped = 64;
    constexpr f32 kStepPastMetres = 1e-3f;
    render::Ray ray = render::ray_through_pixel(camera, x, y, width, height);
    const f32   length = std::sqrt(ray.dir.x * ray.dir.x + ray.dir.y * ray.dir.y + ray.dir.z * ray.dir.z);
    if (length <= 0.f) return std::nullopt;
    for (int skipped = 0; skipped <= kMaxSkipped; ++skipped) {
        const std::optional<render::PickHit> hit = renderer.pick(ray);
        if (!hit) return std::nullopt;
        if (!skip || !skip(hit->actor)) return hit;
        const f32 step = kStepPastMetres / length;
        ray.origin = {hit->point.x + ray.dir.x * step, hit->point.y + ray.dir.y * step, hit->point.z + ray.dir.z * step};
    }
    return std::nullopt;
}

void connect_renderer(EditorController& c, render::PreviewRenderer& renderer, std::function<void()> changed,
                      std::function<bool()> held) {
    c.on_preview([&renderer, changed](ActorId id, const Transform& world) {
        renderer.set_instance_world(id, render::mat4_from_affine(render::affine_from_trs(world)));
        changed();
    });
    c.subscribe([&c, &renderer, changed, held](std::span<const SceneDelta> deltas) {
        const bool reset = std::any_of(deltas.begin(), deltas.end(),
                                       [](const SceneDelta& d) { return d.kind == DeltaKind::Reset; });
        if (reset || held() || !c.session().is_open()) return;
        renderer.apply_deltas(deltas, c.document());
        changed();
    });
    c.on_selection([&renderer, changed, held](const Selection& selection) {
        if (held()) return;
        renderer.set_selection(selection.actors());
        changed();
    });
}

namespace {

template <class Keep>
std::optional<Aabb> placement_bounds(const render::LiveScene& live, std::optional<Aabb> box, Keep keep) {
    const render::SceneData& scene = live.scene();
    std::optional<Aabb>      marker;   // a marker cube counts only where nothing is drawn: it isn't part of the object
    for (u32 placement = 0; placement < scene.placement_actor.size(); ++placement) {
        const u32 actor = scene.placement_actor[placement];
        if (actor >= live.document_actors()) continue;   // a layer's objects reuse the open level's ids
        if (!keep(scene.actor_ids[actor])) continue;
        const Aabb           b = live.world_bounds(placement);
        std::optional<Aabb>& around = live.is_marker(placement) ? marker : box;
        if (!around) {
            around = b;
            continue;
        }
        around->lo = {std::min(around->lo.x, b.lo.x), std::min(around->lo.y, b.lo.y), std::min(around->lo.z, b.lo.z)};
        around->hi = {std::max(around->hi.x, b.hi.x), std::max(around->hi.y, b.hi.y), std::max(around->hi.z, b.hi.z)};
    }
    return box ? box : marker;
}

}  // namespace

std::optional<Aabb> selection_bounds(const render::LiveScene& live, const Selection& selection, const std::optional<Aabb>& screens) {
    if (selection.empty()) return std::nullopt;
    return placement_bounds(live, screens, [&](ActorId id) { return selection.contains(id); });
}

std::optional<Aabb> actor_bounds(const render::LiveScene& live, ActorId actor, const std::optional<Aabb>& screens) {
    return placement_bounds(live, screens, [&](ActorId id) { return id == actor; });
}

}  // namespace echo::ui
