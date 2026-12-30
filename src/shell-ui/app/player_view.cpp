// View > Player eyes (the view from a spawn point at a standing player's eye height) and the player-size ghost
// that follows the pointer over surfaces. Both are view tools: nothing here edits the level.
#include <optional>
#include <string>
#include <utility>

#include <echo/renderer/live_scene.hpp>
#include <ui/kit_catalog.hpp>
#include <ui/rulers.hpp>

#include "command_hooks.hpp"
#include "theme.hpp"
#include "tool_dock.hpp"
#include "viewport_tool_hooks.hpp"
#include "viewport_tools.hpp"
#include "kit_imgui.hpp"

namespace echo::shell {
namespace {

struct EyesView {
    bool              on{};
    render::FlyCamera before;   // the view to go back to
    std::string       level;    // the level it was taken in
};
EyesView g_eyes;

void look_through(Shell& s, const ui::PlayerEyes& eyes) {
    render::FlyCamera& camera = s.viewport.camera;
    if (!g_eyes.on) g_eyes = {true, camera, s.session().settings().level_name};
    camera.eye = eyes.eye;
    camera.yaw = eyes.yaw;
    camera.pitch = 0.f;
    camera.fovy = eyes.fovy;
    log(s, LogLevel::Info, "Player eyes: standing on " + (eyes.team.empty() ? std::string("a") : "a " + std::string(eyes.team)) +
                               " spawn point, eyes about 1.6 m up, with about a headset's field of view (both approximate). Camera > Player's eyes again goes back.");
}

void leave_eyes(Shell& s) {
    if (!std::exchange(g_eyes.on, false)) return;
    s.viewport.camera = g_eyes.before;
}

std::string eyes_unavailable(const Shell& s) {
    if (!s.controller.session().is_open()) return "Open a level first.";
    if (g_eyes.on) return {};
    if (s.viewport.camera.projection != render::Projection::Perspective) return "Player eyes needs the perspective view. Leave the top or side view first.";
    return {};
}

bool jump_to_spawn(Shell& s, bool prefer_selection) {
    if (!eyes_unavailable(s).empty() || s.viewport.camera.projection != render::Projection::Perspective) return false;
    const std::optional<ActorId> selected = prefer_selection ? s.controller.selection().primary() : std::nullopt;
    ui::PlayerEyesChoice         choice = ui::player_eyes_at(s.controller, selected);
    if (!choice.eyes && selected) choice = ui::player_eyes_at(s.controller, std::nullopt);
    if (!choice.eyes) {
        log(s, LogLevel::Info, "Player eyes: " + choice.refusal);
        return false;
    }
    look_through(s, *choice.eyes);
    return true;
}

bool run_eyes(Shell& s) {
    if (g_eyes.on) {
        leave_eyes(s);
        return true;
    }
    return jump_to_spawn(s, true);
}
bool run_eyes_next(Shell& s) { return jump_to_spawn(s, false); }
bool eyes_checked(const Shell&) { return g_eyes.on; }

struct Ghost {
    bool                on{};
    std::optional<Vec3> pinned;
};
Ghost g_ghost;

bool        ghost_active(const Shell&) { return g_ghost.on; }
bool        ghost_checked(const Shell&) { return g_ghost.on; }
std::string ghost_unavailable(const Shell& s) { return s.controller.session().is_open() ? "" : "Open a level first."; }
bool run_ghost(Shell& s) {
    g_ghost = {.on = !g_ghost.on};
    if (g_ghost.on) log(s, LogLevel::Info, "Player-size ghost: point at a surface to stand a player of about 1.8 m there (an approximate size). Click pins it, Esc ends it.");
    return true;
}

// Only real geometry, as Measure: a ghost standing on the sky would say nothing about scale.
std::optional<Vec3> surface_under_pointer(const Shell& s, ImVec2 origin) {
    const ViewportView& v = s.viewport;
    const ImVec2        mouse = ImGui::GetIO().MousePos;
    const ImVec2        pixel(mouse.x - origin.x, mouse.y - origin.y);
    if (!s.renderer || pixel.x < 0.f || pixel.y < 0.f || pixel.x >= static_cast<f32>(v.texture_width) || pixel.y >= static_cast<f32>(v.texture_height)) {
        return std::nullopt;
    }
    const render::Ray ray = render::ray_through_pixel(v.drawn_camera, pixel.x, pixel.y, v.texture_width, v.texture_height);
    if (const std::optional<render::PickHit> hit = s.renderer->pick(ray)) return hit->point;
    return std::nullopt;
}

void ghost_on_viewport(Shell& s, ImVec2 origin, ImVec2, bool, bool clicked) {
    const ImGuiIO& io = ImGui::GetIO();
    if (!io.WantTextInput && tool_dock::map_has_keys() && ImGui::IsKeyPressed(ImGuiKey_Escape, false)) {
        g_ghost = {};
        return;
    }
    const std::optional<Vec3> under = g_ghost.pinned ? g_ghost.pinned : surface_under_pointer(s, origin);
    if (clicked) {
        if (g_ghost.pinned) g_ghost.pinned.reset();
        else if (under) g_ghost.pinned = under;
        else log(s, LogLevel::Info, "Player-size ghost: there is no surface under the pointer. Point at geometry.");
    }
    if (!under) return;

    const ViewportView&      v = s.viewport;
    const render::FlyCamera& camera = v.drawn_camera;
    const Vec3               forward = camera.forward();
    ImDrawList*              draw = ImGui::GetWindowDrawList();
    for (ui::WireSegment line : ui::player_ghost_wire(*under)) {
        if (!ui::clip_in_front(camera.eye, forward, camera.znear, line)) continue;
        const auto a = ui::project_to_pixel(camera, line.a, v.texture_width, v.texture_height);
        const auto b = ui::project_to_pixel(camera, line.b, v.texture_width, v.texture_height);
        if (a && b) draw->AddLine(ImVec2(origin.x + (*a)[0], origin.y + (*a)[1]), ImVec2(origin.x + (*b)[0], origin.y + (*b)[1]), tok::accent, 1.5f);
    }
    const Vec3 head{under->x, under->y + ui::kPlayerHeight, under->z};
    if (const auto top = ui::project_to_pixel(camera, head, v.texture_width, v.texture_height)) {
        const char*  label = g_ghost.pinned ? "Player, about 1.8 m (approximate). Click to move it." : "Player, about 1.8 m (approximate)";
        const ImVec2 size = ImGui::CalcTextSize(label);
        const ImVec2 at(origin.x + (*top)[0] - size.x * 0.5f, origin.y + (*top)[1] - size.y - 8.f);
        draw->AddRectFilled(ImVec2(at.x - 4.f, at.y - 2.f), ImVec2(at.x + size.x + 4.f, at.y + size.y + 2.f), tok::bg_base, 3.f);
        kit::AddText(draw, at, tok::text, kit::text(label));
    }
}

// Read by the tests: id, menu, label, shortcut and parity are literals.
const ExtCommandRegistration kPlayerEyes{{"view.eyes", "View", "Player eyes at a spawn point", "", "op:view.eyes",
                                          run_eyes, eyes_unavailable, eyes_checked}};
const ExtCommandRegistration kPlayerEyesNext{{"view.eyes_next", "View", "Player eyes: next spawn point", "", "op:view.eyes",
                                              run_eyes_next, eyes_unavailable, nullptr}};
const ExtCommandRegistration kPlayerGhost{{"view.ghost", "View", "Player-size ghost under the pointer", "",
                                           "view:a pointer overlay for judging scale by eye; the assistant has no pointer and reads sizes and distances with find",
                                           run_ghost, ghost_unavailable, ghost_checked}};
const ViewportToolRegistration kGhostTool{{"player_ghost", ghost_active, ghost_on_viewport}};

}  // namespace

// Once a frame, level open or not: the assistant's view.eyes arrives here, and a view taken in one level never
// keeps its field of view in the next.
void tick_player_view(Shell& s) {
    if (g_eyes.on && (!s.session().is_open() || s.session().settings().level_name != g_eyes.level)) {
        g_eyes.on = false;
        s.viewport.camera.fovy = g_eyes.before.fovy;
    }
    const std::optional<ui::PlayerEyesRequest> request = ui::take_player_eyes_request();
    if (!request || !s.session().is_open()) return;
    if (request->leave) leave_eyes(s);
    else if (s.viewport.camera.projection == render::Projection::Perspective) look_through(s, request->eyes);
    else log(s, LogLevel::Info, "Player eyes needs the perspective view. Leave the top or side view first.");
}

}  // namespace echo::shell
