#include <echo/bakes/probe_set.hpp>
#include <echo/document-model/document.hpp>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <optional>
#include <string>
#include <vector>

#include <imgui.h>
#include <ImGuizmo.h>   // needs imgui.h first

#include <ui/handle_math.hpp>
#include <ui/move_edit.hpp>
#include <ui/transform_gesture.hpp>
#include <ui/view_hide.hpp>

#include "collision_overlay_ui.hpp"
#include "gizmo_overlay.hpp"
#include "light_overlay.hpp"
#include "panels.hpp"
#include "placement_vary.hpp"
#include "selection_drag.hpp"
#include "theme.hpp"
#include "vertex_snap.hpp"
#include "viewport_tools.hpp"
#include "volumetric_light_ui.hpp"
#include "kit_imgui.hpp"

namespace echo::shell {
namespace {

struct GizmoState {
    ui::TransformGesture gesture;
    ui::GizmoMatrix      handle{};      // what ImGuizmo edits in place while a drag is held
    Tool                 tool{};        // the tool a drag started with; W/E/R mid-drag waits for release
    bool                 drawn{};       // the handles were drawn this frame
    bool                 was_using{};
    bool                 reenable{};    // a cancel switched ImGuizmo off to drop its grab; back on next frame
    // W7-SELECT pivots: the mode and the gizmo's own transform when the drag began, and for EachOrigin every
    // dragged root's start.
    ui::PivotMode                                  pivot{};
    ui::Transform                                  handle_start{};
    std::vector<std::pair<ActorId, ui::Transform>> each_start;
    std::optional<Vec3>                            screen_middle;   // a lone screen: the handles stand there, not at its corner
};

GizmoState g_gizmo;

// A move drag's vertex snap: the selection it drags (sorted, never a candidate) and what the last snap landed on.
struct VertexSnapDrag {
    std::vector<ActorId>      dragged;
    std::optional<SnapSource> landed;
};
VertexSnapDrag g_vertex_snap;

// The box the Centre and Bottom centre pivots read, kept until the selection or the level changes: the drawn bounds
// of the selection, or the box of its origins when nothing of it is drawn.
struct PivotExtent {
    std::size_t publishes{~std::size_t{0}};
    u64         selection{};
    Aabb        box{};
};
PivotExtent g_pivot_extent;

Vec3 pivot_position(const Shell& s, const ui::Transform& last) {
    const ui::EditorController&    c = s.controller;
    const ui::PivotMode            mode = ui::pivot_mode(c);
    const std::span<const ActorId> selected = c.selection().actors();
    if (mode == ui::PivotMode::LastSelected || mode == ui::PivotMode::EachOrigin) return last.pos;
    u64 key = selected.size();
    for (ActorId id : selected) key = key * 1099511628211ull + static_cast<u32>(id);
    if (g_pivot_extent.publishes != c.counters().publishes || g_pivot_extent.selection != key) {
        g_pivot_extent.publishes = c.counters().publishes;
        g_pivot_extent.selection = key;
        std::optional<Aabb> box = s.renderer ? ui::selection_bounds(s.renderer->live_scene(), c.selection()) : std::nullopt;
        if (!box) {
            box = Aabb{last.pos, last.pos};
            for (ActorId id : selected) {
                const std::optional<ui::Transform> at = ui::actor_transform(c, id);
                if (!at) continue;
                box->lo = {std::min(box->lo.x, at->pos.x), std::min(box->lo.y, at->pos.y), std::min(box->lo.z, at->pos.z)};
                box->hi = {std::max(box->hi.x, at->pos.x), std::max(box->hi.y, at->pos.y), std::max(box->hi.z, at->pos.z)};
            }
        }
        g_pivot_extent.box = *box;
    }
    return ui::pivot_point(mode, last.pos, g_pivot_extent.box);
}

// BAKE_LIGHTS §7.4: a lone selected light gets the move and rotate handles. The drag previews through
// preview_light_pose and commits once, on release, through set_light_pose.
struct LightDrag {
    std::optional<LightId> id;
    Trs                    start;
    Trs                    now;
};
LightDrag g_light_drag;

// A lone selected reflection probe gets the move handles; the drag previews its icon and commits once, on release.
struct ProbeDrag {
    std::optional<u32> row;
    Vec3               start{};
    Vec3               now{};
};
ProbeDrag g_probe_drag;

constexpr float kGizmoSizeClipSpace = 0.1f;   // ImGuizmo's default, what every other gizmo draws at

// A selected collision shape gets W/E/R over its box, its size as the matrix's scale. The drag previews through the
// slab handles and commits once, on release, through set_smoothing_box, the call the slab handles use.
struct CollisionDrag {
    std::optional<u64> key;
    Trs                start;
    Trs                now;
    float              gizmo_size{kGizmoSizeClipSpace};
};
CollisionDrag g_collision_drag;

// In face mode the Faces panel's cut box gets W/E/R, its size as the matrix's scale. The box is the tool's state, not
// the document's, so a drag writes it every frame and nothing is committed.
struct CutBoxDrag {
    bool held{};
    Trs  start;       // the box's world pose at the press
    Obb  start_box;   // model space, put back by a cancel
};
CutBoxDrag g_cut_drag;

// The arms end short of the nearest face handle by more than ImGuizmo's 12 px axis pick distance. A dot within
// gizmo_centre_zone() of the centre lies in the gizmo's centre and plane handles at any size.
float collision_gizmo_size(Shell& s, ImVec2 origin, ImVec2 size) {
    const std::optional<float> clearance = collision_face_handle_clearance(s, origin, size);
    if (!clearance) return kGizmoSizeClipSpace;
    const float pixels_per_clip_unit = 0.5f * std::max(size.x, size.y);   // ImGuizmo measures in the longer axis's units
    const float arm = std::max(*clearance - px(20.f), px(16.f));
    return std::min(arm / pixels_per_clip_unit, kGizmoSizeClipSpace);
}
bool      g_light_commit_mutant = false;

ImGuizmo::OPERATION operation_of(Tool tool) {
    switch (tool) {
    case Tool::Rotate: return ImGuizmo::ROTATE;
    case Tool::Scale: return ImGuizmo::SCALE;
    case Tool::Move:
    case Tool::Select: break;
    }
    return ImGuizmo::TRANSLATE;
}

ui::GizmoTool gesture_tool_of(Tool tool) {
    switch (tool) {
    case Tool::Rotate: return ui::GizmoTool::Rotate;
    case Tool::Scale: return ui::GizmoTool::Scale;
    case Tool::Move:
    case Tool::Select: break;
    }
    return ui::GizmoTool::Move;
}

void apply_style() {
    ImGuizmo::Style& style = ImGuizmo::GetStyle();
    style.Colors[ImGuizmo::DIRECTION_X] = to_vec4(tok::axis_x);
    style.Colors[ImGuizmo::DIRECTION_Y] = to_vec4(tok::axis_y);
    style.Colors[ImGuizmo::DIRECTION_Z] = to_vec4(tok::axis_z);
    style.Colors[ImGuizmo::PLANE_X] = to_vec4((tok::axis_x & 0x00FFFFFF) | 0x60000000);
    style.Colors[ImGuizmo::PLANE_Y] = to_vec4((tok::axis_y & 0x00FFFFFF) | 0x60000000);
    style.Colors[ImGuizmo::PLANE_Z] = to_vec4((tok::axis_z & 0x00FFFFFF) | 0x60000000);
    style.Colors[ImGuizmo::SELECTION] = to_vec4(tok::accent);
    style.Colors[ImGuizmo::TEXT] = to_vec4(tok::text);
    style.TranslationLineThickness = px(3);
    style.TranslationLineArrowSize = px(7);
    style.RotationLineThickness = px(2.5f);
    style.RotationOuterLineThickness = px(3);
    style.ScaleLineThickness = px(3);
    style.ScaleLineCircleSize = px(7);
    style.CenterCircleSize = px(6);
}

// Drops ImGuizmo's hold on the mouse so a drag that was cancelled or undone cannot resume.
void release_grab() {
    ImGuizmo::Enable(false);
    g_gizmo.reenable = true;
}

void report(Shell& s, const Status& status) {
    for (const Diagnostic& d : status.diagnostics()) {
        log(s, log_level(d), d.message);
    }
}

void finish(Shell& s) {
    report(s, g_gizmo.gesture.commit(s.controller));
    keep_drag_copies();
}

// The dragged actors and everything under them, sorted: all of it moves with the drag, so none of it is a snap
// target. Once per drag, at its start.
std::vector<ActorId> moving_with(const model::Document& doc, std::vector<ActorId> dragged) {
    std::sort(dragged.begin(), dragged.end());
    std::vector<ActorId> out = dragged;
    for (const model::Actor& actor : doc.actors) {
        std::optional<ActorId> up = actor.parent;
        for (std::size_t depth = 0; up && depth < doc.actors.size(); ++depth) {
            if (std::binary_search(dragged.begin(), dragged.end(), *up)) {
                out.push_back(actor.id);
                break;
            }
            const model::Actor* parent = model::find_actor(doc, *up);
            up = parent ? parent->parent : std::nullopt;
        }
    }
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

// V held in a move drag: the pivot goes to the nearest corner under the cursor, and the handles with it, so the
// selection keeps its offsets and the release commits one step.
void snap_to_vertex(const Shell& s, ImVec2 origin, ui::Transform& to) {
    g_vertex_snap.landed.reset();
    if (!vertex_snap_held(s) || !s.renderer) return;
    const ViewportView& v = s.viewport;
    const ImVec2        mouse = ImGui::GetIO().MousePos;
    const render::Ray   ray = render::ray_through_pixel(v.camera, mouse.x - origin.x, mouse.y - origin.y, v.texture_width, v.texture_height);
    const u32           layers = viewport_layers(s);
    const render::PickFilter view{(layers & render::kViewMarkers) != 0, (layers & render::kViewHiddenInGame) != 0, false, false};
    const std::optional<VertexSnapTarget> target = vertex_snap_target(s.renderer->live_scene(), ray, view, g_vertex_snap.dragged);
    if (!target) return;
    to.pos = target->point;
    // ImGuizmo moves the handle on from where it is drawn
    g_gizmo.handle = ui::gizmo_matrix(g_gizmo.screen_middle ? ui::inspect::shifted(to, *g_gizmo.screen_middle) : to);
    g_vertex_snap.landed = target->source;
}

void draw_snap_chip(SnapSource source) {
    const char* text = ui_text(source == SnapSource::Corner     ? "viewport.snap_corners"
                               : source == SnapSource::HitPoint ? "viewport.snap_surface"
                                                                : "viewport.snap_vertex");
    const ImVec2 at(ImGui::GetIO().MousePos.x + 18.f, ImGui::GetIO().MousePos.y + 18.f);
    const ImVec2 size = ImGui::CalcTextSize(text);
    const f32    pad = 4.f;
    ImDrawList*  draw = ImGui::GetWindowDrawList();
    draw->AddRectFilled(ImVec2(at.x - pad, at.y - pad), ImVec2(at.x + size.x + pad, at.y + size.y + pad), ImGui::GetColorU32(ImGuiCol_PopupBg), pad);
    kit::AddText(draw, at, ImGui::GetColorU32(ImGuiCol_Text), kit::gated_text(text));
}

void finish_light_drag(Shell& s) {
    const LightId id = *g_light_drag.id;
    g_light_drag.id.reset();
    if (g_light_commit_mutant) {
        s.controller.preview_light_pose(id, g_light_drag.start);
        return;
    }
    const Status status = s.controller.set_light_pose(id, g_light_drag.now);
    if (!status.ok()) s.controller.preview_light_pose(id, g_light_drag.start);   // the icon goes back where it was
    report(s, status);
}

// Draws the handles over `g_gizmo.handle` with `g_gizmo.tool`; true when a drag moved them this frame.
bool manipulate(const Shell& s, ImVec2 origin, ImVec2 size) {
    const render::FlyCamera& camera = s.viewport.camera;
    const ui::GizmoMatrix    view = ui::gizmo_matrix(camera.view());
    const ui::GizmoMatrix    proj = ui::gizmo_matrix(camera.proj(size.x / size.y));
    const Tool tool = g_gizmo.tool;
    if (tool == Tool::Select) return false;   // Select shows no arrows

    const float move_step = s.snap_move;
    const bool  snapping = s.snap != ImGui::GetIO().KeyCtrl;   // Ctrl held snaps the other way for this drag
    const float snap[3] = {tool == Tool::Rotate ? s.snap_angle : tool == Tool::Scale ? s.snap_scale : move_step,
                           move_step, move_step};
    // BeginFrame is what clears ImGuizmo's per-frame hotspot latch; without it a handle hovered once
    // can never be grabbed. It opens its own input-less overlay window, so draw on ours afterwards.
    ImDrawList* viewport_draw = ImGui::GetWindowDrawList();
    ImGuizmo::BeginFrame();
    ImGuizmo::SetOrthographic(camera.projection == render::Projection::Ortho);
    ImGuizmo::SetDrawlist(viewport_draw);
    ImGuizmo::SetRect(origin.x, origin.y, size.x, size.y);
    const bool changed = ImGuizmo::Manipulate(view.data(), proj.data(), operation_of(tool),
                                              s.local_space ? ImGuizmo::LOCAL : ImGuizmo::WORLD,
                                              g_gizmo.handle.data(), nullptr, snapping ? snap : nullptr);
    g_gizmo.drawn = true;
    return changed;
}

const model::SceneLight* document_light(Shell& s, LightId id) {
    const std::vector<model::SceneLight>& lights = s.session().document().lights;
    const auto found = std::find_if(lights.begin(), lights.end(), [id](const model::SceneLight& l) { return l.id == id; });
    return found == lights.end() ? nullptr : &*found;
}

// Scale has no meaning for a light (an owner's scale moves it, never its range), so only move and rotate draw.
void draw_light_gizmo(Shell& s, ImVec2 origin, ImVec2 size, bool mouse_down) {
    const std::span<const LightId> lights = s.controller.selection().lights();
    const bool lone = lights.size() == 1;
    if (g_light_drag.id && (!mouse_down || !lone || lights.front() != *g_light_drag.id)) finish_light_drag(s);
    const model::SceneLight* light = lone ? document_light(s, lights.front()) : nullptr;
    if (!light || s.viewport.flying || size.x < 1.f || size.y < 1.f
        || (!g_light_drag.id && s.tool == Tool::Scale)) {
        g_gizmo.was_using = false;
        return;
    }
    if (!g_light_drag.id) {
        const Result<Trs> world = model::light_world_pose(s.session().document(), *light);
        if (!world.ok()) return;
        g_light_drag.start = g_light_drag.now = world.value();
        g_gizmo.handle = ui::gizmo_matrix(world.value());
        g_gizmo.tool = s.tool;
    }
    const bool changed = manipulate(s, origin, size);
    const bool using_now = ImGuizmo::IsUsing();
    if (using_now && !g_gizmo.was_using && !g_light_drag.id) g_light_drag.id = light->id;
    if (g_light_drag.id && changed) {
        g_light_drag.now = ui::transform_from_gizmo(g_gizmo.handle, g_light_drag.start, gesture_tool_of(g_gizmo.tool));
        s.controller.preview_light_pose(*g_light_drag.id, g_light_drag.now);
    }
    if (g_light_drag.id && !using_now) finish_light_drag(s);
    g_gizmo.was_using = using_now;
}

// Lights picked together with objects, or several lights: one set of handles moves them all.
struct MixedDrag {
    std::optional<ui::MoveEdit> edit;
    Trs                         start;
};
MixedDrag g_mixed_drag;

void finish_mixed_drag(Shell& s) {
    report(s, g_mixed_drag.edit->commit());
    g_mixed_drag.edit.reset();
    keep_drag_copies();
}

Trs mixed_handle(Shell& s, const ui::Selection& picked) {
    Trs  last;
    Aabb box;
    bool any = false;
    const auto add = [&](const Trs& at) {
        last = at;
        const Vec3& p = at.pos;
        box.lo = any ? Vec3{std::min(box.lo.x, p.x), std::min(box.lo.y, p.y), std::min(box.lo.z, p.z)} : p;
        box.hi = any ? Vec3{std::max(box.hi.x, p.x), std::max(box.hi.y, p.y), std::max(box.hi.z, p.z)} : p;
        any = true;
    };
    for (LightId id : picked.lights()) {
        const model::SceneLight* light = document_light(s, id);
        if (light == nullptr) continue;
        if (const Result<Trs> world = model::light_world_pose(s.session().document(), *light); world.ok()) add(world.value());
    }
    for (ActorId id : picked.actors()) {
        if (const std::optional<ui::Transform> at = ui::actor_transform(s.controller, id)) add(*at);
    }
    last.pos = ui::pivot_point(g_gizmo.pivot, last.pos, box);
    return last;
}

// True when the selection is one of these, so the handles are not a lone object's or light's.
bool draw_mixed_gizmo(Shell& s, ImVec2 origin, ImVec2 size, bool mouse_down) {
    const ui::Selection& picked = s.controller.selection();
    const bool           mixed = !picked.lights().empty() && picked.lights().size() + picked.actors().size() > 1;
    if (g_mixed_drag.edit && (!mouse_down || !mixed)) finish_mixed_drag(s);
    if (!mixed) return false;
    if (s.viewport.flying || size.x < 1.f || size.y < 1.f) {
        g_gizmo.was_using = false;
        return true;
    }
    if (!g_mixed_drag.edit) {
        g_gizmo.pivot = ui::pivot_mode(s.controller);
        g_mixed_drag.start = mixed_handle(s, picked);
        g_gizmo.handle = ui::gizmo_matrix(g_mixed_drag.start);
        g_gizmo.tool = s.tool;
    }
    const bool changed = manipulate(s, origin, size);
    const bool using_now = ImGuizmo::IsUsing();
    if (using_now && !g_gizmo.was_using && !g_mixed_drag.edit) {
        if (ImGui::GetIO().KeyAlt) make_drag_copies(s);
        g_mixed_drag.edit.emplace(s.controller);
        if (!g_mixed_drag.edit->begin()) {
            g_mixed_drag.edit.reset();
            drop_drag_copies(s);
            release_grab();
        }
    }
    if (g_mixed_drag.edit && changed) {
        const Trs now = ui::transform_from_gizmo(g_gizmo.handle, g_mixed_drag.start, gesture_tool_of(g_gizmo.tool));
        g_mixed_drag.edit->change([&now](const Trs& start) { return ui::pivoted_transform(g_gizmo.pivot, g_mixed_drag.start, now, start); });
    }
    if (g_mixed_drag.edit && !using_now) finish_mixed_drag(s);
    g_gizmo.was_using = using_now;
    return true;
}

void finish_probe_drag(Shell& s) {
    const u32 row = *g_probe_drag.row;
    g_probe_drag.row.reset();
    preview_probe(std::nullopt);
    report(s, s.controller.move_reflection_probe(row, g_probe_drag.now));
}

// True when a probe is selected, so the handles are the probe's and no light's.
bool draw_probe_gizmo(Shell& s, ImVec2 origin, ImVec2 size, bool mouse_down) {
    const std::optional<u32> row = selected_probe(s);
    if (g_probe_drag.row && (!mouse_down || row != g_probe_drag.row)) finish_probe_drag(s);
    if (!row) return false;
    if (s.viewport.flying || size.x < 1.f || size.y < 1.f) {
        g_gizmo.was_using = false;
        return true;
    }
    if (!g_probe_drag.row) {
        const bakes::ProbeSet set = bakes::probe_set_from_body(*bakes::document_probe_set(s.session().document()));
        g_probe_drag.start = g_probe_drag.now = set.probes[*row].position;
        Trs pose;
        pose.pos = g_probe_drag.start;
        g_gizmo.handle = ui::gizmo_matrix(pose);
        g_gizmo.tool = s.tool == Tool::Select ? Tool::Select : Tool::Move;
    }
    const bool changed = manipulate(s, origin, size);
    const bool using_now = ImGuizmo::IsUsing();
    if (using_now && !g_gizmo.was_using && !g_probe_drag.row) g_probe_drag.row = row;
    if (g_probe_drag.row && changed) {
        Trs start;
        start.pos = g_probe_drag.start;
        g_probe_drag.now = ui::transform_from_gizmo(g_gizmo.handle, start, ui::GizmoTool::Move).pos;
        preview_probe(std::pair{*g_probe_drag.row, g_probe_drag.now});
    }
    if (g_probe_drag.row && !using_now) finish_probe_drag(s);
    g_gizmo.was_using = using_now;
    return true;
}

// VOLLIGHT: a selected volumetric light gets W/E/R about its centre in its own axes; the drag previews its wireframe
// and commits once, on release.
struct VolumeDrag {
    std::optional<u32>      row;
    codecs::VolumetricLight start{};
    Trs                     frame;
    codecs::VolumetricLight now{};
};
VolumeDrag g_volume_drag;

void finish_volume_drag(Shell& s) {
    const u32 row = *g_volume_drag.row;
    g_volume_drag.row.reset();
    preview_volumetric_light(std::nullopt);
    if (std::memcmp(&g_volume_drag.now, &g_volume_drag.start, sizeof g_volume_drag.now) == 0) return;
    report(s, s.controller.set_volumetric_light(row, g_volume_drag.now, "Move soft light block"));
}

bool draw_volume_gizmo(Shell& s, ImVec2 origin, ImVec2 size, bool mouse_down) {
    const std::optional<u32> row = selected_volumetric_light(s);
    if (g_volume_drag.row && (!mouse_down || row != g_volume_drag.row)) finish_volume_drag(s);
    if (!row) return false;
    if (s.viewport.flying || size.x < 1.f || size.y < 1.f) {
        g_gizmo.was_using = false;
        return true;
    }
    if (!g_volume_drag.row) {
        g_volume_drag.start = g_volume_drag.now = s.controller.volumetric_lights()[*row];
        g_volume_drag.frame = codecs::volume_frame(g_volume_drag.start);
        g_gizmo.handle = ui::gizmo_matrix(g_volume_drag.frame);
        g_gizmo.tool = s.tool;
    }
    const bool changed = manipulate(s, origin, size);
    const bool using_now = ImGuizmo::IsUsing();
    if (using_now && !g_gizmo.was_using && !g_volume_drag.row) g_volume_drag.row = row;
    if (g_volume_drag.row && changed) {
        const Trs to = ui::transform_from_gizmo(g_gizmo.handle, g_volume_drag.frame, gesture_tool_of(g_gizmo.tool));
        g_volume_drag.now = codecs::volume_moved(g_volume_drag.start, g_volume_drag.frame, to);
        preview_volumetric_light(std::pair{*g_volume_drag.row, g_volume_drag.now});
    }
    if (g_volume_drag.row && !using_now) finish_volume_drag(s);
    g_gizmo.was_using = using_now;
    return true;
}

constexpr f32 kMinCollisionHalf = 0.01f;   // the card's 0.02 m smallest size

Trs pose_of(const Obb& box) {
    Trs pose;
    pose.pos = box.pos;
    pose.rot = box.rot;
    pose.scale = {box.half.x * 2.f, box.half.y * 2.f, box.half.z * 2.f};
    return pose;
}

Obb box_of(const Trs& pose) {
    return Obb{pose.pos, pose.rot,
               {std::max(std::abs(pose.scale.x) * 0.5f, kMinCollisionHalf), std::max(std::abs(pose.scale.y) * 0.5f, kMinCollisionHalf),
                std::max(std::abs(pose.scale.z) * 0.5f, kMinCollisionHalf)}};
}

constexpr f32 kMinCutHalf = 0.001f;   // the Faces panel's smallest half size

Trs cut_box_world(const Trs& prop, const Obb& box) {
    Trs pose;
    pose.pos = ui::inspect::local_to_world(prop, box.pos);
    pose.rot = ui::inspect::quat_mul(prop.rot, box.rot);
    pose.scale = {box.half.x * 2.f * prop.scale.x, box.half.y * 2.f * prop.scale.y, box.half.z * 2.f * prop.scale.z};
    return pose;
}

// The inverse of cut_box_world, so a drag round-trips exactly even under a prop's non-uniform scale.
Obb cut_box_local(const Trs& prop, const Trs& pose) {
    const Quat inverse{-prop.rot.x, -prop.rot.y, -prop.rot.z, prop.rot.w};
    const auto half = [](f32 world, f32 scale) { return scale != 0.f ? std::max(std::abs(world / scale) * 0.5f, kMinCutHalf) : kMinCutHalf; };
    return Obb{ui::inspect::world_to_local(prop, pose.pos), ui::inspect::quat_mul(inverse, pose.rot),
               {half(pose.scale.x, prop.scale.x), half(pose.scale.y, prop.scale.y), half(pose.scale.z, prop.scale.z)}};
}

void draw_cut_box_gizmo(Shell& s, ImVec2 origin, ImVec2 size) {
    const std::optional<std::pair<Trs, Obb>> shown = shown_cut_box(s);
    if (!shown || s.viewport.flying || size.x < 1.f || size.y < 1.f) {
        g_cut_drag.held = false;
        g_gizmo.was_using = false;
        return;
    }
    const auto& [prop, box] = *shown;
    if (!g_cut_drag.held) {
        g_cut_drag.start = cut_box_world(prop, box);
        g_cut_drag.start_box = box;
        g_gizmo.handle = ui::gizmo_matrix(g_cut_drag.start);
        g_gizmo.tool = s.tool;
    }
    const bool changed = manipulate(s, origin, size);
    const bool using_now = ImGuizmo::IsUsing();
    if (using_now && !g_gizmo.was_using) g_cut_drag.held = true;
    if (g_cut_drag.held && changed) {
        set_cut_box(cut_box_local(prop, ui::transform_from_gizmo(g_gizmo.handle, g_cut_drag.start, gesture_tool_of(g_gizmo.tool))));
    }
    if (!using_now) g_cut_drag.held = false;
    g_gizmo.was_using = using_now;
}

void finish_collision_drag(Shell& s) {
    const u64 key = *g_collision_drag.key;
    g_collision_drag.key.reset();
    const Obb    box = box_of(g_collision_drag.now);
    const Status status = s.controller.set_smoothing_box(key, box);
    if (status.ok()) hold_collision_box(key, box);
    else preview_collision_box(std::nullopt);
    report(s, status);
}

// True when a collision shape is selected, so the handles are its and no light's.
bool draw_collision_gizmo(Shell& s, ImVec2 origin, ImVec2 size, bool mouse_down) {
    const std::optional<std::pair<u64, Obb>> selected = selected_collision_box(s);
    if (g_collision_drag.key && (!mouse_down || !selected || selected->first != *g_collision_drag.key)) finish_collision_drag(s);
    if (!selected) return false;
    if (s.viewport.flying || size.x < 1.f || size.y < 1.f) {
        g_gizmo.was_using = false;
        return true;
    }
    if (!g_collision_drag.key) {
        g_collision_drag.start = g_collision_drag.now = pose_of(selected->second);
        g_gizmo.handle = ui::gizmo_matrix(g_collision_drag.start);
        g_gizmo.tool = s.tool;
    }
    // Its arms would otherwise run through the shape's face handles and take their presses. Held while dragging, so
    // a scale drag growing the box does not resize the gizmo under the mouse.
    if (!g_collision_drag.key && !ImGuizmo::IsUsing()) g_collision_drag.gizmo_size = collision_gizmo_size(s, origin, size);
    ImGuizmo::SetGizmoSizeClipSpace(g_collision_drag.gizmo_size);
    const bool changed = manipulate(s, origin, size);
    ImGuizmo::SetGizmoSizeClipSpace(kGizmoSizeClipSpace);
    const bool using_now = ImGuizmo::IsUsing();
    if (using_now && !g_gizmo.was_using && !g_collision_drag.key) g_collision_drag.key = selected->first;
    if (g_collision_drag.key && changed) {
        g_collision_drag.now = ui::transform_from_gizmo(g_gizmo.handle, g_collision_drag.start, gesture_tool_of(g_gizmo.tool));
        preview_collision_box(box_of(g_collision_drag.now));
    }
    if (g_collision_drag.key && !using_now) finish_collision_drag(s);
    g_gizmo.was_using = using_now;
    return true;
}

}  // namespace

bool gizmo_hot() { return g_gizmo.drawn && (ImGuizmo::IsOver() || ImGuizmo::IsUsing()); }

void cancel_drag(Shell& s) {
    if (g_cut_drag.held) {
        g_cut_drag.held = false;
        set_cut_box(g_cut_drag.start_box);
        release_grab();
        return;
    }
    if (g_collision_drag.key) {
        g_collision_drag.key.reset();
        preview_collision_box(std::nullopt);
        release_grab();
        return;
    }
    if (g_probe_drag.row) {
        g_probe_drag.row.reset();
        preview_probe(std::nullopt);
        release_grab();
        return;
    }
    if (g_light_drag.id) {
        s.controller.preview_light_pose(*g_light_drag.id, g_light_drag.start);
        g_light_drag.id.reset();
        release_grab();
        return;
    }
    if (cancel_selection_drag(s)) return;
    if (g_mixed_drag.edit) {
        g_mixed_drag.edit->cancel();
        g_mixed_drag.edit.reset();
        drop_drag_copies(s);
        release_grab();
        return;
    }
    if (!g_gizmo.gesture.active()) return;
    g_gizmo.gesture.cancel(s.controller);
    drop_drag_copies(s);
    release_grab();
}

void draw_gizmo(Shell& s, ImVec2 origin, ImVec2 size) {
    static const bool styled = (apply_style(), true);
    (void)styled;
    if (g_gizmo.reenable) {
        ImGuizmo::Enable(true);
        g_gizmo.reenable = false;
    }
    g_gizmo.drawn = false;
    draw_placement_options(s);
    if (face_mode(s)) {
        if (g_gizmo.gesture.active()) finish(s);
        draw_cut_box_gizmo(s, origin, size);
        return;
    }

    ui::EditorController&  c = s.controller;
    std::optional<ActorId> primary = c.selection().primary();
    const bool             mouse_down = ImGui::IsMouseDown(ImGuiMouseButton_Left);
    if (!g_gizmo.gesture.active() && draw_mixed_gizmo(s, origin, size, mouse_down)) return;
    if (g_gizmo.gesture.active() && (!mouse_down || !primary)) finish(s);
    if (!primary && !g_gizmo.gesture.active()) {
        if (!draw_volume_gizmo(s, origin, size, mouse_down) && !draw_probe_gizmo(s, origin, size, mouse_down) && !draw_collision_gizmo(s, origin, size, mouse_down)) {
            draw_light_gizmo(s, origin, size, mouse_down);
        }
        return;
    }
    if (g_light_drag.id) finish_light_drag(s);
    if (g_collision_drag.key) finish_collision_drag(s);
    if (!primary || s.viewport.flying || size.x < 1.f || size.y < 1.f) {
        g_gizmo.was_using = false;
        return;
    }
    const std::optional<ui::Transform> current = ui::actor_transform(c, *primary);
    if (!current || move_blocked(s, *primary)) return;

    if (!g_gizmo.gesture.active()) {
        g_gizmo.pivot = ui::pivot_mode(c);
        g_gizmo.screen_middle = c.selection().actors().size() == 1 ? screen_middle(s, *primary) : std::nullopt;
        g_gizmo.handle_start = *current;
        if (g_gizmo.screen_middle) g_gizmo.handle_start = ui::inspect::shifted(*current, *g_gizmo.screen_middle);
        else g_gizmo.handle_start.pos = pivot_position(s, *current);
        g_gizmo.handle = ui::gizmo_matrix(g_gizmo.handle_start);
        g_gizmo.tool = s.tool;
    }
    const Tool tool = g_gizmo.tool;
    const bool changed = manipulate(s, origin, size);

    const bool using_now = ImGuizmo::IsUsing();
    if (using_now && !g_gizmo.was_using && !g_gizmo.gesture.active()) {
        if (ImGui::GetIO().KeyAlt && make_drag_copies(s)) primary = c.selection().primary();
        std::vector<ActorId> movable;
        for (ActorId id : c.selection().actors()) {
            if (!move_blocked(s, id)) movable.push_back(id);
        }
        if (g_gizmo.gesture.begin(c, movable, *primary)) {
            g_gizmo.each_start.clear();
            if (g_gizmo.pivot == ui::PivotMode::EachOrigin) {
                for (ActorId root : c.preview_roots()) {
                    if (const std::optional<ui::Transform> start = ui::actor_transform(c, root)) g_gizmo.each_start.emplace_back(root, *start);
                }
            }
            g_vertex_snap.dragged = moving_with(c.document(), std::move(movable));
        } else {
            drop_drag_copies(s);
            release_grab();
        }
    }
    const bool snap_key_down = tool == Tool::Move && g_gizmo.gesture.active() && vertex_snap_held(s);
    if (g_gizmo.gesture.active() && (changed || (snap_key_down && ImGui::IsKeyPressed(ImGuiKey_V, false)))) {
        // The gizmo sits on the pivot; the last selected object follows it, and the gesture moves the rest with that
        // object. With the pivot on the object itself (LastSelected) the two transforms are the same one.
        const ui::Transform handle_now = ui::transform_from_gizmo(g_gizmo.handle, g_gizmo.handle_start, gesture_tool_of(tool));
        const Vec3          middle = g_gizmo.screen_middle.value_or(Vec3{});
        ui::Transform       to = g_gizmo.screen_middle ? ui::inspect::shifted(handle_now, {-middle.x, -middle.y, -middle.z})
                                 : g_gizmo.pivot == ui::PivotMode::LastSelected
                                     ? ui::transform_from_gizmo(g_gizmo.handle, g_gizmo.gesture.pivot_start(), gesture_tool_of(tool))
                                     : ui::pivoted_transform(g_gizmo.pivot, g_gizmo.handle_start, handle_now, g_gizmo.gesture.pivot_start());
        if (tool == Tool::Move) snap_to_vertex(s, origin, to);
        g_gizmo.gesture.update(c, to);
        if (g_gizmo.pivot == ui::PivotMode::EachOrigin && tool != Tool::Move && g_gizmo.gesture.active()) {
            for (const auto& [root, start] : g_gizmo.each_start) {
                if (root != g_gizmo.gesture.pivot()) c.preview_transform(root, ui::pivoted_transform(g_gizmo.pivot, g_gizmo.handle_start, handle_now, start));
            }
        }
        if (!g_gizmo.gesture.active()) {   // an undo or open ended the preview
            keep_drag_copies();
            release_grab();
        }
    }
    if (!snap_key_down) g_vertex_snap.landed.reset();
    if (g_vertex_snap.landed) draw_snap_chip(*g_vertex_snap.landed);
    if (g_gizmo.gesture.active() && !using_now) finish(s);
    g_gizmo.was_using = using_now;
}

}  // namespace echo::shell
