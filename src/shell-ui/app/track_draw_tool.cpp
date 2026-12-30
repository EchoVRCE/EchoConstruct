// Gameplay > Draw payload track: click points in the viewport to continue the track from the selected point (or the
// track's end); Enter adds them all as one undo entry, Esc forgets them. The agent's way is track.insert per point.
#include <optional>
#include <string>

#include <echo/renderer/live_scene.hpp>
#include <ui/kit_catalog.hpp>
#include <ui/payload_track.hpp>

#include "command_hooks.hpp"
#include "theme.hpp"
#include "viewport_tool_hooks.hpp"
#include "viewport_tools.hpp"
#include "kit_imgui.hpp"

namespace echo::shell {
namespace {

ui::TrackDraw g_draw;
Vec3          g_draw_from{};   // where the point the draw continues from stood when the draw began
u64           g_draw_generation{}, g_draw_revision{};

// The end of the level's track; the walk over the level's objects is redone only after an edit.
std::optional<ActorId> level_track_end(const Shell& s) {
    static u64                    generation = ~0ull, revision = ~0ull;
    static std::optional<ActorId> end;
    const ui::EditorController&   c = s.controller;
    if (generation != c.document_generation() || revision != c.edit_revision()) {
        generation = c.document_generation();
        revision = c.edit_revision();
        const Result<ui::PayloadTrack> track = ui::payload_track(c.document());
        end = track.has_value() ? std::optional<ActorId>(track.value().points.back().id) : std::nullopt;
    }
    return end;
}

// The selected track point, the end of the selected cart's track, else the end of the level's track.
std::optional<ActorId> draw_start(const Shell& s) {
    if (!s.controller.session().is_open()) return std::nullopt;
    const model::Document& doc = s.controller.document();
    if (const std::span<const ActorId> picked = s.controller.selection().actors(); picked.size() == 1) {
        if (const model::Actor* a = model::find_actor(doc, picked.front())) {
            if (ui::is_track_point(*a)) return a->id;
            if (ui::is_track_mover(*a))
                if (const Result<ui::PayloadTrack> track = ui::payload_track(doc, a->id); track.has_value()) return track.value().points.back().id;
        }
    }
    return level_track_end(s);
}

std::string draw_unavailable(const Shell& s) {
    if (!s.controller.session().is_open()) return "Open a level first.";
    if (!draw_start(s)) return "This map has no payload cart yet. Add one from Library > Gameplay > Cart and track.";
    return {};
}

bool draw_active(const Shell&) { return g_draw.active(); }

bool toggle_draw(Shell& s) {
    if (g_draw.active()) {
        g_draw.cancel();
        return true;
    }
    const std::optional<ActorId> start = draw_start(s);
    const model::Actor*          from = start ? model::find_actor(s.controller.document(), *start) : nullptr;
    if (from == nullptr) return false;
    if (measure_mode()) toggle_measure_mode(s);
    g_draw.begin(*start);
    g_draw_from = from->transform.pos;
    g_draw_generation = s.controller.document_generation();
    g_draw_revision = s.controller.edit_revision();
    log(s, LogLevel::Info, "Draw track: click points in the viewport. Enter adds them to the track, Esc cancels.");
    return true;
}

std::optional<Vec3> surface_under(const Shell& s, ImVec2 pixel) {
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

void finish_draw(Shell& s) {
    const std::size_t count = g_draw.points().size();
    const Status      done = g_draw.finish(s.controller, s.session().map_name());
    for (const Diagnostic& d : done.diagnostics()) log(s, log_level(d), d.message);
    if (done.ok() && count > 0) log(s, LogLevel::Info, "Added " + std::to_string(count) + (count == 1 ? " track point." : " track points.") + " One undo takes them all back.");
}

// False once the point the draw continues from is gone (another level, or an edit removed it); looked up again
// only after an edit.
bool start_still_there(const Shell& s) {
    const ui::EditorController& c = s.controller;
    if (c.document_generation() != g_draw_generation) return false;
    if (c.edit_revision() == g_draw_revision) return true;
    g_draw_revision = c.edit_revision();
    const model::Actor* from = model::find_actor(c.document(), g_draw.after());
    if (from == nullptr || !ui::is_track_point(*from)) return false;
    g_draw_from = from->transform.pos;
    return true;
}

void draw_viewport(Shell& s, ImVec2 origin, ImVec2, bool, bool clicked) {
    if (!start_still_there(s)) {
        g_draw.cancel();
        log(s, LogLevel::Info, "Draw track: the track point the draw started from is gone, so the draw was cancelled. Nothing was added.");
        return;
    }
    const ImGuiIO& io = ImGui::GetIO();
    if (!io.WantTextInput) {
        if (ImGui::IsKeyPressed(ImGuiKey_Enter, false) || ImGui::IsKeyPressed(ImGuiKey_KeypadEnter, false)) {
            finish_draw(s);
            return;
        }
        if (ImGui::IsKeyPressed(ImGuiKey_Escape, false)) {
            g_draw.cancel();
            return;
        }
    }
    const std::optional<Vec3> under = surface_under(s, ImVec2(io.MousePos.x - origin.x, io.MousePos.y - origin.y));
    if (clicked) {
        if (under) g_draw.add(*under);
        else log(s, LogLevel::Info, "Draw track: there is no surface under the pointer. Click on geometry.");
    }

    ImDrawList*           draw = ImGui::GetWindowDrawList();
    std::optional<ImVec2> last = on_screen(s, origin, g_draw_from);
    if (last) draw->AddCircle(*last, 5.f, tok::accent, 0, 2.f);
    const auto extend = [&](Vec3 world, bool placed) {
        const std::optional<ImVec2> next = on_screen(s, origin, world);
        if (last && next) draw->AddLine(*last, *next, tok::accent, placed ? 2.f : 1.f);
        if (next && placed) draw->AddCircleFilled(*next, 4.f, tok::accent);
        last = next;
    };
    for (const Vec3& p : g_draw.points()) extend(p, true);
    if (under) extend(*under, false);

    const std::size_t count = g_draw.points().size();
    const std::string label = count == 0 ? "Draw track: click the first point. Esc cancels."
                                         : std::to_string(count) + (count == 1 ? " point" : " points") + ". Enter adds, Esc cancels.";
    const ImVec2 at(io.MousePos.x + 16.f, io.MousePos.y + 16.f);
    const ImVec2 size = ImGui::CalcTextSize(label.c_str());
    draw->AddRectFilled(ImVec2(at.x - 4.f, at.y - 2.f), ImVec2(at.x + size.x + 4.f, at.y + size.y + 2.f), tok::bg_base, 3.f);
    kit::AddText(draw, at, tok::text, kit::text(label.c_str()));
}

// Read by the tests: id, menu, label, shortcut and parity are literals.
const ExtCommandRegistration kDrawTrack{{"track.draw", "Gameplay", "Draw payload track", "", "op:track.insert",
                                         toggle_draw, draw_unavailable, draw_active}};
const ViewportToolRegistration kDrawTrackTool{{"track.draw", draw_active, draw_viewport}};

}  // namespace
}  // namespace echo::shell
