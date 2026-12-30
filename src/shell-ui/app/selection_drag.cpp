#include "selection_drag.hpp"

#include <algorithm>
#include <cmath>
#include <optional>
#include <vector>

#include <echo/document-model/physics_tunables.hpp>
#include <echo/document-model/scene_lights.hpp>
#include <ui/door_opening.hpp>
#include <ui/move_edit.hpp>
#include <ui/transform_gesture.hpp>
#include <ui/shell_layout.hpp>
#include <ui/ux6_parts.hpp>

#include "commands.hpp"
#include "gizmo_overlay.hpp"
#include "light_overlay.hpp"
#include "panels.hpp"
#include "theme.hpp"
#include "viewport_tools.hpp"

namespace echo::shell {
namespace {

struct Picked {
    std::vector<ActorId> actors;
    std::vector<LightId> lights;

    bool operator==(const Picked&) const = default;
};

Picked picked_now(const Shell& s) {
    const ui::Selection& selection = s.controller.selection();
    return {{selection.actors().begin(), selection.actors().end()}, {selection.lights().begin(), selection.lights().end()}};
}

void report(Shell& s, std::span<const Diagnostic> problems) {
    for (const Diagnostic& d : problems) log(s, log_level(d), d.message);
}

// The first of `ids` where it stands now; nothing when it is gone.
std::optional<Vec3> first_position(Shell& s, const Picked& ids) {
    const std::span<const ActorId> actors(ids.actors.data(), std::min<std::size_t>(ids.actors.size(), 1));
    const std::span<const LightId> lights(ids.lights.data(), actors.empty() ? std::min<std::size_t>(ids.lights.size(), 1) : 0);
    const ui::SharedPose           pose = ui::shared_pose(s.controller, actors, lights);
    if (!pose.position[0] || !pose.position[1] || !pose.position[2]) return std::nullopt;
    return Vec3{static_cast<f32>(*pose.position[0]), static_cast<f32>(*pose.position[1]), static_cast<f32>(*pose.position[2])};
}

// The last copies and where they were made: Duplicate again moves the next ones by the same step.
struct LastCopies {
    Picked ids;
    Vec3   made_at{};
};
std::optional<LastCopies> g_last_copies;

struct DragCopies {
    std::optional<ui::BatchScope> step;
    Picked                        originals;
};
DragCopies g_drag_copies;

struct BodyDrag {
    bool                        armed{};
    bool                        copies{};
    Vec3                        grabbed{};   // the point under the press; the drag plane goes through it
    Vec3                        normal{};
    std::optional<ui::MoveEdit> edit;
};
BodyDrag g_body;

render::Ray mouse_ray(const Shell& s, ImVec2 origin) {
    const ViewportView& v = s.viewport;
    const ImVec2        mouse = ImGui::GetIO().MousePos;
    return render::ray_through_pixel(v.camera, mouse.x - origin.x, mouse.y - origin.y, v.texture_width, v.texture_height);
}

std::optional<Vec3> picked_point_under_mouse(Shell& s, ImVec2 origin) {
    const ImVec2         mouse(ImGui::GetIO().MousePos.x - origin.x, ImGui::GetIO().MousePos.y - origin.y);
    const ui::Selection& selection = s.controller.selection();
    for (const auto& [light, at] : drawn_light_icons()) {
        if (!selection.contains_light(light) || std::hypot(at.x - mouse.x, at.y - mouse.y) > px(14)) continue;
        return first_position(s, {{}, {light}});
    }
    const std::optional<ClickHit> hit = click_hit(s, mouse.x, mouse.y);
    if (!hit || !selection.contains(hit->at.actor)) return std::nullopt;
    return hit->at.point;
}

f32 dot(const Vec3& a, const Vec3& b) { return a.x * b.x + a.y * b.y + a.z * b.z; }

std::optional<Vec3> on_drag_plane(const render::Ray& ray) {
    constexpr f32 kFarthest = 5000.f;   // near the horizon one pixel would throw the selection out of the map
    const f32     along = dot(ray.dir, g_body.normal);
    if (std::abs(along) < 1e-4f) return std::nullopt;
    const f32 t = dot(render::vec3_sub(g_body.grabbed, ray.origin), g_body.normal) / along;
    if (t <= 0.f || t * render::vec3_length(ray.dir) > kFarthest) return std::nullopt;
    return render::vec3_add(ray.origin, render::vec3_scale(ray.dir, t));
}

f32 to_step(f32 value, f32 step) { return step > 0.f ? std::round(value / step) * step : value; }

// Copies the selection where it stands, files the copies with their originals and selects them, within the open undo
// step. What to tell the user about the copies' scripts; nullopt when nothing was copied, the reason is logged.
std::optional<std::string> duplicate_in_place(Shell& s) {
    ui::EditorController& c = s.controller;
    pick_door_frames(s);
    const Picked originals = picked_now(s);
    if (originals.actors.empty() && originals.lights.empty()) {   // a probe or another single thing
        const Status status = c.duplicate_selected(Vec3{});
        report(s, status.diagnostics());
        return status.ok() ? std::optional<std::string>("") : std::nullopt;
    }
    const ui::EditorController::CopySet set{.objects = originals.actors, .lights = originals.lights};
    const auto                          made = c.copy_objects(std::span(&set, 1), "Duplicate");
    report(s, made.diagnostics());
    if (!made.has_value()) return std::nullopt;
    Picked                                    copies = picked_now(s);
    const ui::EditorController::ObjectCopies& pairs = made.value().front();
    file_copies(s, ObjectIds{pairs.originals, pairs.light_originals}, ObjectIds{pairs.actors, pairs.lights});
    if (const std::optional<Vec3> at = first_position(s, copies)) g_last_copies = LastCopies{std::move(copies), *at};
    return ui::copy_note(made.diagnostics());
}

}  // namespace

void pick_door_frames(Shell& s) {
    const Picked               now = picked_now(s);
    const std::vector<ActorId> whole = ui::with_door_frames(s.controller, now.actors);
    if (whole.size() > now.actors.size()) s.controller.select_box(whole, now.lights, ui::SelectMode::Replace);
}

void duplicate_selection(Shell& s) {
    ui::EditorController& c = s.controller;
    const Picked          before = picked_now(s);
    if (!s.session().is_open() || (before.actors.empty() && before.lights.empty() && !c.selection().scene_object())) return;
    cancel_drag(s);

    std::optional<Vec3> step;   // how far the last copies were moved, when they are what is picked now
    if (g_last_copies && g_last_copies->ids == before) {
        if (const std::optional<Vec3> at = first_position(s, before)) step = render::vec3_sub(*at, g_last_copies->made_at);
    }
    ui::BatchScope undo_step(c, "Duplicate", false);
    const std::optional<std::string> note = duplicate_in_place(s);
    if (!note) return;
    const bool moved = step && render::vec3_length(*step) > 1e-4f;
    if (moved) {
        ui::MoveEdit edit(c);
        if (edit.begin()) {
            edit.offset(*step);
            report(s, edit.commit().diagnostics());
        }
    }
    undo_step.commit();
    const bool disc = std::ranges::any_of(before.actors, [&s](ActorId id) {
        const model::Actor* actor = model::find_actor(s.session().document(), id);
        return actor != nullptr && model::physics::is_disc(*actor);
    });
    if (disc) log(s, LogLevel::Info, "Duplicated the disc: the copy is an extra disc, not the game's disc");
    const std::string told = moved ? "" : "Copied in the same place. Drag it to move it.";
    if (new_layout() && !(told + *note).empty()) message(s, told + (told.empty() || note->empty() ? "" : " ") + *note);
    else if (!new_layout() && !told.empty()) log(s, LogLevel::Info, told);
}

bool make_drag_copies(Shell& s) {
    g_drag_copies.originals = picked_now(s);
    g_drag_copies.step.emplace(s.controller, "Duplicate", false);
    const std::optional<std::string> note = duplicate_in_place(s);
    if (!note) {
        drop_drag_copies(s);
        return false;
    }
    if (new_layout() && !note->empty()) message(s, *note);
    return true;
}

void keep_drag_copies() {
    if (!g_drag_copies.step) return;
    g_drag_copies.step->commit();
    g_drag_copies.step.reset();
}

void drop_drag_copies(Shell& s) {
    if (!g_drag_copies.step) return;
    g_drag_copies.step->rollback();
    g_drag_copies.step.reset();
    s.controller.select_box(g_drag_copies.originals.actors, g_drag_copies.originals.lights, ui::SelectMode::Replace);
}

bool drag_copies_open() { return g_drag_copies.step.has_value(); }

bool selection_drag_armed() { return g_body.armed; }

bool run_selection_drag(Shell& s, ImVec2 origin, ImVec2 image, bool press) {
    if (press) {
        const std::optional<Vec3> at = picked_point_under_mouse(s, origin);
        if (!at) return false;
        const render::FlyCamera& camera = s.viewport.camera;
        const Vec3               forward = camera.forward();
        const bool               sees_floor = camera.projection == render::Projection::Perspective && std::abs(forward.y) > 0.2f;
        g_body.armed = true;
        g_body.copies = ImGui::GetIO().KeyAlt;
        g_body.grabbed = *at;
        g_body.normal = sees_floor ? Vec3{0.f, 1.f, 0.f} : forward;
    }
    if (!g_body.armed) return false;
    if (!ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
        g_body.armed = false;
        if (g_body.edit) {
            report(s, g_body.edit->commit().diagnostics());
            g_body.edit.reset();
            keep_drag_copies();
        }
        return true;
    }
    if (!g_body.edit) {
        if (!ImGui::IsMouseDragging(ImGuiMouseButton_Left)) return true;
        g_body.armed = !g_body.copies || make_drag_copies(s);
        if (!g_body.armed) return true;
        g_body.edit.emplace(s.controller);
        if (!g_body.edit->begin()) {
            g_body.edit.reset();
            g_body.armed = false;
            drop_drag_copies(s);
            log(s, LogLevel::Warning, "What you picked is locked, so it can't be moved.");
            return true;
        }
    }
    const ImVec2 mouse = ImGui::GetIO().MousePos;
    const bool   inside = mouse.x >= origin.x && mouse.y >= origin.y && mouse.x < origin.x + image.x && mouse.y < origin.y + image.y;
    if (!inside) return true;
    if (const std::optional<Vec3> at = on_drag_plane(mouse_ray(s, origin))) {
        const bool snapping = s.snap != ImGui::GetIO().KeyCtrl;   // Ctrl held snaps the other way, as on the arrows
        const f32  grid = snapping ? s.snap_move : 0.f;
        const Vec3 by = render::vec3_sub(*at, g_body.grabbed);
        g_body.edit->offset({to_step(by.x, grid), to_step(by.y, grid), to_step(by.z, grid)});
    }
    return true;
}

bool cancel_selection_drag(Shell& s) {
    if (!g_body.edit) return false;
    g_body.edit->cancel();
    g_body.edit.reset();
    g_body.armed = false;
    drop_drag_copies(s);
    return true;
}

}  // namespace echo::shell
