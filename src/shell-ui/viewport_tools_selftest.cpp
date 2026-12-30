// The viewport tools' part of --selftest: a real renderer wired to the controller the way the app
// wires it, then pick -> select -> drag -> commit -> undo, asserted on the Document, the undo stack
// and the renderer's live instances. Undo must restore the exact bits, not a nearby value.

#include <ui/transform_gesture.hpp>

#include <chrono>
#include <cmath>
#include <cstring>
#include <memory>
#include <ostream>
#include <string>
#include <unordered_set>
#include <vector>

#include <echo/renderer/affine.hpp>
#include <echo/renderer/mesh_scene.hpp>
#include <echo/renderer/scene.hpp>
#include <ui/mesh_source.hpp>

namespace echo::ui {

namespace {

class Checks {
public:
    explicit Checks(std::ostream& out) : out_(out) {}
    void say(bool ok, const std::string& what) {
        if (!ok) ++failures_;
        out_ << (ok ? "ok   " : "FAIL ") << "viewport tools: " << what << "\n";
    }
    std::ostream& note() { return out_ << "     viewport tools: "; }
    int failures() const noexcept { return failures_; }

private:
    std::ostream& out_;
    int           failures_ = 0;
};

template <class T>
bool same_bits(const T& a, const T& b) {
    return std::memcmp(&a, &b, sizeof a) == 0;
}
bool near(f32 a, f32 b, f32 tolerance) { return std::abs(a - b) <= tolerance; }

bool quat_matches(const Quat& a, const Quat& b) {
    return std::abs(a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w) > 1.f - 1e-5f;
}

bool shifted_x(const Aabb& moved, const Aabb& start, f32 dx) {
    constexpr f32 kTolerance = 1e-3f;
    return near(moved.lo.x, start.lo.x + dx, kTolerance) && near(moved.hi.x, start.hi.x + dx, kTolerance)
           && near(moved.lo.y, start.lo.y, kTolerance) && near(moved.hi.z, start.hi.z, kTolerance);
}

f32 distance(Vec3 a, Vec3 b) {
    return std::sqrt((a.x - b.x) * (a.x - b.x) + (a.y - b.y) * (a.y - b.y) + (a.z - b.z) * (a.z - b.z));
}

Quat mul(const Quat& a, const Quat& b) {
    return {a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y, a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
            a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w, a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z};
}

void gizmo_matrix_checks(Checks& r, const Transform& t) {
    const GizmoMatrix direct = gizmo_matrix(t);
    const GizmoMatrix via_mat4 = gizmo_matrix(render::mat4_from_affine(render::affine_from_trs(t)));
    r.say(direct == via_mat4, "the gizmo matrix of a transform equals the transposed world matrix");
    r.say(same_bits(transform_from_gizmo(direct, t, GizmoTool::Move), t),
          "an untouched move handle reads back the exact transform");
    const Transform rotated = transform_from_gizmo(direct, t, GizmoTool::Rotate);
    r.say(quat_matches(rotated.rot, t.rot) && same_bits(rotated.pos, t.pos),
          "the rotate handle reads the rotation back");
    const Transform scaled = transform_from_gizmo(direct, t, GizmoTool::Scale);
    r.say(near(scaled.scale.x, t.scale.x, 1e-4f * std::abs(t.scale.x)) &&
              near(scaled.scale.z, t.scale.z, 1e-4f * std::abs(t.scale.z)),
          "the scale handle reads the scale back");

    Transform mirrored = t;
    mirrored.scale.x = -2.f * std::abs(t.scale.x);
    const GizmoMatrix m = gizmo_matrix(mirrored);
    r.say(quat_matches(transform_from_gizmo(m, mirrored, GizmoTool::Rotate).rot, mirrored.rot) &&
              transform_from_gizmo(m, mirrored, GizmoTool::Scale).scale.x < 0.f,
          "a mirrored (negative) scale survives the rotate and scale handles");
}

// Root actors with no children, drawn by at least one placement: moving one moves nothing else, so
// its selection bounds are exactly its own.
std::vector<ActorId> lone_drawn_actors(const EditorController& c, const render::LiveScene& live) {
    std::unordered_set<u32> parents;
    std::unordered_set<u32> roots;
    for (const model::Actor& a : c.document().actors) {
        if (a.parent) parents.insert(static_cast<u32>(*a.parent));
        else roots.insert(static_cast<u32>(a.id));
    }
    std::unordered_set<u32>  seen;
    std::vector<ActorId>     out;
    const render::SceneData& scene = live.scene();
    for (u32 actor : scene.placement_actor) {
        if (actor == render::SceneData::kNoActor || actor >= scene.actor_ids.size()) continue;
        const u32 id = static_cast<u32>(scene.actor_ids[actor]);
        if (roots.contains(id) && !parents.contains(id) && seen.insert(id).second) out.push_back(scene.actor_ids[actor]);
    }
    return out;
}

void undo_to(EditorController& c, std::size_t depth) {
    while (c.session().commands().undo_depth() > depth && c.undo()) {
    }
}

}  // namespace

int viewport_tools_selftest(const HeadlessOptions& options, std::ostream& out) {
    Checks r(out);
    Result<render::PreviewPtr> created = render::PreviewRenderer::create({});
    if (!created.ok()) {
        r.note() << "n/a  no D3D12 device on this machine\n";
        return 0;
    }
    render::PreviewRenderer& renderer = *created.value();

    EditorController c;
    load_headless_sources(c.session(), options);
    r.say(c.open_stock_level(options.corpus, options.level).ok(), "the level opened for the viewport");
    if (!c.session().is_open()) return r.failures();
    EditorSession& s = c.session();
    renderer.set_scene(render::build_scene(s.document(), 1));
    CorpusMeshProvider        statics(s.corpus(), MeshBucket::Instanced);
    CorpusMeshProvider        dynamics(s.corpus(), MeshBucket::MeshList);
    CorpusMaterialProvider    material_files(s.corpus());
    render::MaterialCatalogue catalogue(&material_files);
    renderer.set_mesh_scene(render::build_mesh_scene(renderer.scene(), {&statics, &dynamics, &catalogue, false}));
    connect_renderer(c, renderer, [] {});
    const render::LiveScene& live = renderer.live_scene();

    // Pick: frame each candidate and click the centre of the view; the nearest hit must be it.
    constexpr u32         kWidth = 1280, kHeight = 720;
    std::vector<ActorId>  candidates = lone_drawn_actors(c, live);
    std::optional<ActorId> picked;
    std::vector<double>    pick_ms;
    std::size_t            tried = 0;
    for (ActorId id : candidates) {
        if (++tried > 200) break;
        c.select(std::span<const ActorId>(&id, 1), SelectMode::Replace);
        const std::optional<Aabb> box = selection_bounds(live, c.selection());
        if (!box) continue;
        render::FlyCamera camera;
        camera.frame(*box, static_cast<f32>(kWidth) / kHeight);
        const auto start = std::chrono::steady_clock::now();
        const std::optional<ActorId> hit = pick_actor(renderer, camera, kWidth * 0.5f, kHeight * 0.5f, kWidth, kHeight);
        pick_ms.push_back(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
        if (hit == id) {
            picked = id;
            break;
        }
    }
    c.clear_selection();
    r.say(picked.has_value(), "clicking the centre of a framed actor picks that actor (" + std::to_string(tried) +
                                  " framed)");
    double slowest = 0;
    for (double ms : pick_ms) slowest = std::max(slowest, ms);
    r.note() << "B4 pick slowest=" << slowest << " ms over " << pick_ms.size() << " clicks\n";
    if (!picked) return r.failures();
    const ActorId a = *picked;
    // The second actor must stand apart from the first, or a swing about the pivot cannot show.
    const Vec3 a_pos = actor_transform(c, a)->pos;
    ActorId    b{};
    for (ActorId id : candidates) {
        if (id != a && distance(actor_transform(c, id)->pos, a_pos) > 1.f) {
            b = id;
            break;
        }
    }
    r.say(static_cast<u32>(b) != 0, "a second lone actor stands over a metre away");
    if (static_cast<u32>(b) == 0) return r.failures();

    c.select(std::span<const ActorId>(&a, 1), click_select_mode(false, false));
    r.say(c.selection().size() == 1 && c.selection().primary() == a, "a plain click selects the picked actor");
    r.say(live.selection().size() == 1 && live.selection()[0] == a, "the renderer outlines the selection");
    c.select(std::span<const ActorId>(&b, 1), click_select_mode(true, false));
    r.say(c.selection().size() == 2 && c.selection().primary() == b, "Ctrl+click adds a second actor");
    c.select(std::span<const ActorId>(&a, 1), click_select_mode(false, true));
    r.say(c.selection().size() == 2, "Shift+click on a selected actor keeps it selected once");
    c.select(std::span<const ActorId>(&b, 1), click_select_mode(true, false));
    r.say(c.selection().size() == 1 && c.selection().contains(a), "Ctrl+click on a selected actor removes it");
    r.say(live.selection().size() == 1, "the outline follows the multi-selection");

    const Transform   start = *actor_transform(c, a);
    const Aabb        bounds_start = *selection_bounds(live, c.selection());
    const std::size_t depth = s.commands().undo_depth();
    gizmo_matrix_checks(r, start);

    // Drag the move handle 1.5 m along X, then release.
    TransformGesture drag;
    r.say(drag.begin(c, c.selection().actors(), a), "grabbing the handle starts a drag");
    GizmoMatrix handle = gizmo_matrix(start);
    handle[12] += 1.5f;
    const Transform moved = transform_from_gizmo(handle, start, GizmoTool::Move);
    drag.update(c, moved);
    r.say(same_bits(*actor_transform(c, a), start), "a drag leaves the document untouched");
    r.say(shifted_x(*selection_bounds(live, c.selection()), bounds_start, 1.5f), "a drag moves the drawn actor");
    r.say(drag.commit(c).ok(), "mouse-up commits the drag");
    r.say(s.commands().undo_depth() == depth + 1, "one drag is one undo entry");
    r.say(same_bits(*actor_transform(c, a), moved), "the committed transform is the dragged one");
    r.say(shifted_x(*selection_bounds(live, c.selection()), bounds_start, 1.5f), "the commit keeps the pixels");
    r.say(c.undo() && same_bits(*actor_transform(c, a), start), "undo restores the exact transform");
    r.say(same_bits(*selection_bounds(live, c.selection()), bounds_start), "undo restores the exact drawn bounds");
    r.say(c.redo() && same_bits(*actor_transform(c, a), moved), "redo re-applies the drag");
    undo_to(c, depth);

    // Cancel (Escape) and an undo mid-drag both put everything back and record nothing.
    drag.begin(c, c.selection().actors(), a);
    drag.update(c, moved);
    drag.cancel(c);
    r.say(same_bits(*actor_transform(c, a), start) && s.commands().undo_depth() == depth,
          "Escape cancels a drag without an undo entry");
    const Aabb cancelled = *selection_bounds(live, c.selection());
    r.say(shifted_x(cancelled, bounds_start, 0.f), "a cancelled drag redraws the actor where it was");
    drag.begin(c, c.selection().actors(), a);
    drag.update(c, moved);
    c.undo();
    drag.update(c, moved);
    r.say(!drag.active() && !c.previewing(), "undo during a drag ends the drag");
    undo_to(c, depth);
    r.say(same_bits(*actor_transform(c, a), start), "the actor is back after undo mid-drag");

    // Rotate two roots 90 degrees about the pivot: the other root swings round it rigidly.
    const Transform b_start = *actor_transform(c, b);
    c.select(std::span<const ActorId>(&b, 1), SelectMode::Add);
    c.select(std::span<const ActorId>(&a, 1), SelectMode::Add);
    drag.begin(c, c.selection().actors(), a);
    Transform turned = start;
    const f32 half = 0.70710678f;
    turned.rot = mul(Quat{0.f, half, 0.f, half}, start.rot);
    const Transform pivot_now = transform_from_gizmo(gizmo_matrix(turned), start, GizmoTool::Rotate);
    drag.update(c, pivot_now);
    r.say(drag.commit(c).ok(), "a two-actor rotation commits");
    const Transform b_now = *actor_transform(c, b);
    r.say(near(distance(b_now.pos, start.pos), distance(b_start.pos, start.pos), 1e-2f) &&
              !same_bits(b_now.pos, b_start.pos),
          "the second actor swings round the pivot at the same distance");
    r.say(quat_matches(actor_transform(c, a)->rot, turned.rot), "the pivot turned 90 degrees");
    undo_to(c, depth);
    r.say(same_bits(*actor_transform(c, a), start) && same_bits(*actor_transform(c, b), b_start),
          "undo restores both actors exactly");
    return r.failures();
}

}  // namespace echo::ui
