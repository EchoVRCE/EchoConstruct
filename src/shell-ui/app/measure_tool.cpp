#include <cmath>
#include <cstdio>
#include <optional>
#include <string>

#include <echo/renderer/live_scene.hpp>
#include <ui/kit_catalog.hpp>
#include <ui/rulers.hpp>

#include "panels.hpp"
#include "theme.hpp"
#include "tool_dock.hpp"
#include "ui_kit.hpp"
#include "kit_imgui.hpp"
#include "viewport_tools.hpp"

namespace echo::shell {
namespace {

struct Measure {
    bool                active{};
    std::optional<Vec3> from;
    std::optional<Vec3> to;
};
Measure g_measure;

// Only real geometry: a point on the sky or the ground fallback would give a made-up distance.
std::optional<Vec3> surface_hit(const Shell& s, ImVec2 pixel) {
    const ViewportView& v = s.viewport;
    if (!s.renderer || pixel.x < 0.f || pixel.y < 0.f || pixel.x >= static_cast<f32>(v.texture_width)
        || pixel.y >= static_cast<f32>(v.texture_height)) {
        return std::nullopt;
    }
    const render::Ray ray = render::ray_through_pixel(v.camera, pixel.x, pixel.y, v.texture_width, v.texture_height);
    if (const std::optional<render::PickHit> hit = s.renderer->pick(ray)) return hit->point;
    return std::nullopt;
}

std::optional<ImVec2> on_screen(const Shell& s, ImVec2 origin, Vec3 world) {
    const auto pixel = ui::project_to_pixel(s.viewport.camera, world, s.viewport.texture_width, s.viewport.texture_height);
    if (!pixel) return std::nullopt;
    return ImVec2(origin.x + (*pixel)[0], origin.y + (*pixel)[1]);
}

void draw_label(ImDrawList* draw, ImVec2 at, const char* text) {
    const ImVec2 size = ImGui::CalcTextSize(text);
    draw->AddRectFilled(ImVec2(at.x - 4.f, at.y - 2.f), ImVec2(at.x + size.x + 4.f, at.y + size.y + 2.f), IM_COL32(0, 0, 0, 170), 3.f);
    kit::AddText(draw, at, IM_COL32_WHITE, kit::gated_text(text));
}

void keep_measurement(Shell& s) {
    if (!g_measure.from || !g_measure.to) return;
    const ui::RulerChange kept = ui::keep_ruler(s.controller, *g_measure.from, *g_measure.to);
    if (!kept.refusal.empty()) {
        log(s, LogLevel::Info, "Measure: " + kept.refusal);
        return;
    }
    const ui::Ruler* ruler = ui::find_ruler(s.controller, kept.id);
    log(s, LogLevel::Info, "Kept " + (ruler ? ruler->label : std::string("the ruler")) + ". It stays in the viewport until you remove it from the Rulers list.");
    g_measure.from.reset();
    g_measure.to.reset();
}

// Kept rulers stay on screen whether or not Measure is on. A ruler with one end behind the camera is cut at the
// screen's edge, not dropped.
void draw_rulers(const Shell& s, ImVec2 origin) {
    const ui::RulerSet& set = ui::rulers(s.controller);
    if (!set.shown || set.rulers.empty()) return;
    const render::FlyCamera& camera = s.viewport.camera;
    const Vec3               forward = camera.forward();
    ImDrawList*              draw = ImGui::GetWindowDrawList();
    for (const ui::Ruler& r : set.rulers) {
        ui::WireSegment line{r.from, r.to};
        if (!ui::clip_in_front(camera.eye, forward, camera.znear, line)) continue;
        const std::optional<ImVec2> a = on_screen(s, origin, line.a), b = on_screen(s, origin, line.b);
        if (!a || !b) continue;
        draw->AddLine(*a, *b, tok::accent, 2.f);
        draw->AddCircleFilled(*a, 3.f, tok::accent);
        draw->AddCircleFilled(*b, 3.f, tok::accent);
        draw_label(draw, ImVec2((a->x + b->x) * 0.5f + 8.f, (a->y + b->y) * 0.5f + 8.f), r.label.c_str());
    }
}

// The list Measure shows while it is on: Keep, show or hide, and each kept ruler with Remove.
void draw_ruler_list(Shell& s, ImVec2 origin) {
    ImGui::SetNextWindowPos(ImVec2(origin.x + px(12.f), origin.y + px(56.f)), ImGuiCond_Appearing);
    const ImGuiWindowFlags flags = ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings
                                   | ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoDocking;
    if (kit::Begin(kit::label("Rulers"), nullptr, flags)) {
        const bool measured = g_measure.from && g_measure.to;
        if (kit::Button("Keep", kit::Kind::Primary, kit::Size::Sm, nullptr, ui::shown_text(measured ? nullptr : "Measure two points first. Keep makes that line stay as a ruler."))) {
            keep_measurement(s);
        }
        const ui::RulerSet& set = ui::rulers(s.controller);
        ImGui::SameLine();
        bool shown = set.shown;
        if (kit::Toggle("Show rulers", &shown)) ui::show_rulers(s.controller, shown);
        u32 remove = 0;
        for (const ui::Ruler& r : set.rulers) {
            ImGui::PushID(static_cast<int>(r.id));
            if (kit::Button("Remove", kit::Kind::Secondary, kit::Size::Sm)) remove = r.id;
            ImGui::SameLine();
            kit::TextUnformatted(kit::text(r.label.c_str()));
            ImGui::PopID();
        }
        if (remove != 0) ui::remove_ruler(s.controller, remove);
    }
    ImGui::End();
}

}  // namespace

bool measure_mode() { return g_measure.active; }

void toggle_measure_mode(Shell& s) {
    g_measure = {.active = !g_measure.active};
    if (g_measure.active) log(s, LogLevel::Info, "Measure: click two points in the viewport. K keeps the line as a ruler. Esc or M ends it.");
}

void measure_viewport(Shell& s, ImVec2 origin, bool drawable, bool clicked) {
    const ImGuiIO& io = ImGui::GetIO();
    if (!io.WantTextInput && tool_dock::map_has_keys() && !io.KeyCtrl && !io.KeyAlt
        && !s.viewport.flying) {
        if (ImGui::IsKeyPressed(ImGuiKey_M, false)) toggle_measure_mode(s);
        else if (g_measure.active && ImGui::IsKeyPressed(ImGuiKey_Escape, false)) g_measure = {};
        else if (g_measure.active && ImGui::IsKeyPressed(ImGuiKey_K, false)) keep_measurement(s);
    }
    if (std::string notice = ui::take_rulers_notice(); !notice.empty()) log(s, LogLevel::Warning, std::move(notice));
    if (!drawable) return;
    draw_rulers(s, origin);
    if (!g_measure.active) return;

    const ImVec2              pixel(io.MousePos.x - origin.x, io.MousePos.y - origin.y);
    const std::optional<Vec3> under = surface_hit(s, pixel);
    if (clicked) {
        if (!under) {
            log(s, LogLevel::Info, "Measure: there is no surface under the pointer. Click on geometry.");
        } else if (!g_measure.from || g_measure.to) {
            g_measure.from = under;
            g_measure.to.reset();
        } else {
            g_measure.to = under;
            log(s, LogLevel::Info, "Measured " + ui::distance_text(*g_measure.from, *g_measure.to) + ". K keeps it as a ruler.");
        }
    }

    ImDrawList* draw = ImGui::GetWindowDrawList();
    const ImU32 colour = tok::accent;
    const std::optional<Vec3> end = g_measure.to ? g_measure.to : under;
    std::string label = g_measure.from ? std::string() : "Measure: click the first point";
    if (g_measure.from) {
        const std::optional<ImVec2> a = on_screen(s, origin, *g_measure.from);
        if (a) draw->AddCircleFilled(*a, 4.f, colour);
        if (end) {
            const std::optional<ImVec2> b = on_screen(s, origin, *end);
            if (a && b) draw->AddLine(*a, *b, colour, 2.f);
            if (b) draw->AddCircleFilled(*b, 4.f, colour);
            label = ui::distance_text(*g_measure.from, *end);
        } else {
            label = "Measure: point at a surface for the second point";
        }
    }
    draw_label(draw, ImVec2(io.MousePos.x + 16.f, io.MousePos.y + 16.f), label.c_str());
    draw_ruler_list(s, origin);
}

}  // namespace echo::shell
