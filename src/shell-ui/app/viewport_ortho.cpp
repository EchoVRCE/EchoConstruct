#include "viewport_ortho.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <optional>

#include <echo/renderer/camera.hpp>
#include <echo/renderer/preview.hpp>
#include <ui/transform_gesture.hpp>

#include "agent/ops_viewport.hpp"
#include "frame_hooks.hpp"
#include "shell.hpp"

namespace echo::shell {
namespace {

ViewAxis g_last_axis = ViewAxis::Perspective;

f32 viewport_aspect(const ViewportView& v) {
    return v.want_height != 0 ? static_cast<f32>(v.want_width) / static_cast<f32>(v.want_height) : 16.f / 9.f;
}

// What F would frame: the selection, else the drawn level (app_main's framing bounds).
Aabb framed_box(Shell& s) {
    if (const std::optional<Aabb> box = ui::selection_bounds(s.renderer->live_scene(), s.controller.selection())) return *box;
    const render::MeshScene& mesh = s.renderer->mesh_scene();
    return mesh.has_bounds ? mesh.bounds : s.renderer->scene().focus;
}

render::AxisView axis_of(ViewAxis axis) {
    switch (axis) {
        case ViewAxis::Front: return render::AxisView::Front;
        case ViewAxis::Side: return render::AxisView::Side;
        default: return render::AxisView::Top;
    }
}

}  // namespace

void set_view_axis(Shell& s, ViewAxis axis) {
    if (!s.renderer || !s.session().is_open()) return;
    ViewportView& v = s.viewport;
    if (axis == ViewAxis::Perspective) {
        v.camera.projection = render::Projection::Perspective;
    } else {
        const Aabb box = framed_box(s);
        render::view_along_axis(v.camera, axis_of(axis), box, viewport_aspect(v));
        const Vec3 centre = render::vec3_scale(render::vec3_add(box.lo, box.hi), 0.5f);
        v.orbit_distance = std::max(render::vec3_length(render::vec3_sub(centre, v.camera.eye)), 0.5f);
    }
    g_last_axis = axis;
    redraw_viewport(s);
}

ViewAxis view_axis(const Shell& s) {
    return s.viewport.camera.projection == render::Projection::Ortho ? g_last_axis : ViewAxis::Perspective;
}

const char* view_axis_name(ViewAxis axis) {
    switch (axis) {
        case ViewAxis::Top: return "Top";
        case ViewAxis::Front: return "Front";
        case ViewAxis::Side: return "Side";
        default: return "Perspective";
    }
}

void reframe_view_axis(Shell& s, ViewAxis before) {
    if (before != ViewAxis::Perspective) set_view_axis(s, before);
}

void take_agent_camera_view(Shell& s) {
    switch (agent::take_camera_view_request()) {
        case agent::CameraViewRequest::None: return;
        case agent::CameraViewRequest::Perspective: set_view_axis(s, ViewAxis::Perspective); return;
        case agent::CameraViewRequest::Top: set_view_axis(s, ViewAxis::Top); return;
        case agent::CameraViewRequest::Front: set_view_axis(s, ViewAxis::Front); return;
        case agent::CameraViewRequest::Side: set_view_axis(s, ViewAxis::Side); return;
    }
}

f32 stepped_snap(f32 step, bool finer) noexcept {
    return std::clamp(finer ? step * 0.5f : step * 2.f, kSnapStepMin, kSnapStepMax);
}

void step_snap_grid(Shell& s, bool finer) {
    s.snap_move = stepped_snap(s.snap_move, finer);
    char text[128];
    std::snprintf(text, sizeof text, s.snap ? "Grid step %.2f m" : "Grid step %.2f m (snap is off: hold Ctrl while dragging to snap)",
                  s.snap_move);
    toast(s, LogLevel::Info, text);
}

}  // namespace echo::shell
