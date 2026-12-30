// FW-VOLUMES volume point tool (FEATURES_MASTER_DESIGN 2.2 GUI): a push path's points, or the point an
// out-of-bounds return zone sends players back to.
#include <ui/volume_kinds.hpp>

#include <cstdio>
#include <optional>
#include <string>
#include <vector>

#include <imgui.h>

#include <ui/box_select.hpp>

#include "add_catalog.hpp"
#include "commands.hpp"
#include "panels.hpp"
#include "shell.hpp"
#include "theme.hpp"
#include "viewport_tool_hooks.hpp"
#include "kit_imgui.hpp"

namespace echo::shell {
namespace {

struct PointTool {
    bool              active{};
    std::string       kind;
    AddPlace          place;
    std::vector<Vec3> points;
};
PointTool g_tool;

bool single_point() { return g_tool.kind != "push_path"; }

void finish(Shell& s, const Status& placed) {
    for (const Diagnostic& d : placed.diagnostics()) log(s, log_level(d), d.message);
    if (placed.ok()) g_tool = {};
}

std::string number(f32 v) {
    char text[32];
    std::snprintf(text, sizeof text, "%.4f", v);
    return text;
}

void place_return(Shell& s, Vec3 back) {
    const model::mode::PartArg args[] = {{"x", number(back.x)}, {"y", number(back.y)}, {"z", number(back.z)}};
    finish(s, place_volume_kind(s, g_tool.kind, g_tool.place, args));
}

// The points picked so far, numbered and joined in order, as the camera that drew this frame sees them.
void draw_markers(const Shell& s, ImDrawList* draw, ImVec2 origin, ImVec2 image) {
    std::optional<ImVec2> previous;
    for (std::size_t i = 0; i < g_tool.points.size(); ++i) {
        const Vec3& p = g_tool.points[i];
        const std::optional<ui::ScreenRect> at = ui::projected_rect(s.viewport.drawn_camera, Aabb{p, p}, image.x, image.y);
        if (!at) {
            previous.reset();
            continue;
        }
        const ImVec2 dot(origin.x + at->x0, origin.y + at->y0);
        if (previous) draw->AddLine(*previous, dot, tok::warn, 2.f);
        draw->AddCircleFilled(dot, 5.f, tok::warn);
        const std::string n = std::to_string(i + 1);
        kit::AddText(draw, ImVec2(dot.x + 7.f, dot.y - 7.f), tok::text, kit::text(n.c_str()));
        previous = dot;
    }
}

bool tool_active(const Shell& s) {
    note_volume_shell(s);
    return g_tool.active;
}

void on_viewport(Shell& s, ImVec2 origin, ImVec2 image, bool, bool clicked) {
    if (ImGui::IsKeyPressed(ImGuiKey_Escape)) {
        log(s, LogLevel::Info, "Volume points cancelled.");
        g_tool = {};
        return;
    }
    ImDrawList* draw = ImGui::GetForegroundDrawList();
    const std::string hint = single_point() ? "Click where players come back to. Esc cancels."
                                            : "Push path: " + std::to_string(g_tool.points.size()) + " points. Click to add, Enter places, Esc cancels.";
    kit::AddText(draw, ImVec2(origin.x + 12.f, origin.y + 12.f), tok::text, kit::text(hint.c_str()));
    draw_markers(s, draw, origin, image);
    if (!single_point() && ImGui::IsKeyPressed(ImGuiKey_Enter)) {
        finish(s, place_volume_kind(s, g_tool.kind, g_tool.place, {}, g_tool.points));
        return;
    }
    if (!clicked || image.x <= 0.f || image.y <= 0.f) return;
    const ImVec2 mouse = ImGui::GetMousePos();
    const ImVec2 pixel((mouse.x - origin.x) * static_cast<f32>(s.viewport.texture_width) / image.x,
                       (mouse.y - origin.y) * static_cast<f32>(s.viewport.texture_height) / image.y);
    const std::optional<ui::SurfaceHit> hit = viewport_hit_at(s, pixel);
    if (!hit) {
        log(s, LogLevel::Info, "That click is on the sky; click a surface.");
        return;
    }
    if (single_point()) {
        place_return(s, hit->point);
        return;
    }
    if (g_tool.points.size() >= ui::volumes::kPathMaxPoints) {
        log(s, LogLevel::Warning, "A push path takes at most 64 points; press Enter to place it.");
        return;
    }
    g_tool.points.push_back(hit->point);
}

const ViewportToolRegistration kVolumePoints{ViewportTool{"volume_points", &tool_active, &on_viewport}};

}  // namespace

void start_volume_points(Shell& s, std::string_view kind_key, const AddPlace& place) {
    g_tool = PointTool{true, std::string(kind_key), place, {}};
    log(s, LogLevel::Info, single_point() ? "Click where players come back to." : "Click the push path's points, then press Enter.");
}

}  // namespace echo::shell
