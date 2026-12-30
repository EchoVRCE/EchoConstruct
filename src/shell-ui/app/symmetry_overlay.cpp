// View > Symmetry check: outlines every drawn object that has no twin under the map's own symmetry, as
// agent/symmetry_measure.hpp measures it, or says that the map has none. A click on an outlined object selects it.
#include <array>
#include <cmath>
#include <cstdio>
#include <memory>
#include <optional>
#include <string>

#include <echo/renderer/live_scene.hpp>
#include <ui/kit_catalog.hpp>

#include "agent/bridge.hpp"
#include "agent/symmetry_measure.hpp"
#include "command_hooks.hpp"
#include "theme.hpp"
#include "viewport_tool_hooks.hpp"
#include "viewport_tools.hpp"
#include "kit_imgui.hpp"

namespace echo::shell {
namespace {

struct Overlay {
    bool                   active{};
    u64                    generation{~0ull}, revision{~0ull};   // the document the marks were measured on
    agent::SymmetryOverlay shown;
};
Overlay g_overlay;

// Measured again only after an edit: the snapshot is the agent's own row build.
const agent::SymmetryOverlay& measured(const Shell& s) {
    const ui::EditorController& c = s.controller;
    if (g_overlay.generation != c.document_generation() || g_overlay.revision != c.edit_revision()) {
        g_overlay.generation = c.document_generation();
        g_overlay.revision = c.edit_revision();
        const render::LiveScene*                          live = s.renderer ? &s.renderer->live_scene() : nullptr;
        const std::shared_ptr<const agent::SceneSnapshot> snap = agent::build_snapshot(c, agent::DocVer{}, live);
        g_overlay.shown = agent::symmetry_overlay(*snap, [live](ActorId id) { return live != nullptr && agent::draws_mesh(*live, id); });
    }
    return g_overlay.shown;
}

std::string cm(f32 metres) { return std::to_string(static_cast<int>(std::lround(metres * 100.f))) + " cm"; }

std::string kind_text(const agent::SymmetryOverlay& o) {
    char at[64];
    if (o.closest == agent::MapSymmetry::HalfTurn) {
        std::snprintf(at, sizeof(at), "x %.2f, z %.2f", o.centre_x, o.centre_z);
        return std::string("a half-turn about the upright line at ") + at;
    }
    const bool across_x = o.closest == agent::MapSymmetry::MirrorX;
    std::snprintf(at, sizeof(at), "%s = %.2f", across_x ? "x" : "z", across_x ? o.centre_x : o.centre_z);
    return std::string("a mirror across ") + at;
}

std::string summary(const agent::SymmetryOverlay& o) {
    if (o.judged < agent::kFewestJudged) return "Symmetry check: this map draws too few objects to have a symmetry.";
    if (!o.found) {
        if (o.closest == agent::MapSymmetry::None) return "Symmetry check: no symmetry found. No two objects of this map are the same size.";
        return "Symmetry check: no symmetry found. The closest is " + kind_text(o) + ", where " + std::to_string(o.twins) + " of "
               + std::to_string(o.judged) + " objects have a twin.";
    }
    if (o.unmatched.empty()) return "Symmetry check: all " + std::to_string(o.judged) + " objects have a twin under " + kind_text(o) + ".";
    return "Symmetry check: " + std::to_string(o.unmatched.size()) + " of " + std::to_string(o.judged) + " objects have no twin, or one that is out of place, under "
           + kind_text(o) + ". Click an outlined object to select it.";
}

std::string mark_text(const Shell& s, const agent::SymmetryOverlay::Mark& mark) {
    const model::Actor* a = model::find_actor(s.controller.document(), mark.id);
    if (a == nullptr) return {};
    const std::string name = ui::actor_label(*a, s.controller.session().names());
    return mark.off ? name + ": its twin is " + cm(*mark.off) + " out of place" : name + " has no twin";
}

bool overlay_active(const Shell&) { return g_overlay.active; }

std::string overlay_unavailable(const Shell& s) { return s.controller.session().is_open() ? std::string() : "Open a level first."; }

bool toggle_overlay(Shell& s) {
    g_overlay.active = !g_overlay.active;
    g_overlay.generation = ~0ull;
    if (g_overlay.active) log(s, LogLevel::Info, summary(measured(s)) + " Esc ends it.");
    return true;
}

// The box's outline on screen, or nothing when a corner is behind the camera.
std::optional<std::array<ImVec2, 8>> corners_on_screen(const Shell& s, ImVec2 origin, const Aabb& b) {
    std::array<ImVec2, 8> out;
    for (int i = 0; i < 8; ++i) {
        const Vec3 corner{i & 1 ? b.hi.x : b.lo.x, i & 2 ? b.hi.y : b.lo.y, i & 4 ? b.hi.z : b.lo.z};
        const auto pixel = ui::project_to_pixel(s.viewport.camera, corner, s.viewport.texture_width, s.viewport.texture_height);
        if (!pixel) return std::nullopt;
        out[static_cast<std::size_t>(i)] = ImVec2(origin.x + (*pixel)[0], origin.y + (*pixel)[1]);
    }
    return out;
}

void overlay_viewport(Shell& s, ImVec2 origin, ImVec2 image, bool, bool clicked) {
    const ImGuiIO& io = ImGui::GetIO();
    if (!io.WantTextInput && ImGui::IsKeyPressed(ImGuiKey_Escape, false)) {
        g_overlay.active = false;
        return;
    }
    const agent::SymmetryOverlay& o = measured(s);
    ImDrawList*                   draw = ImGui::GetWindowDrawList();
    static constexpr int          kEdges[12][2] = {{0, 1}, {2, 3}, {4, 5}, {6, 7}, {0, 2}, {1, 3}, {4, 6}, {5, 7}, {0, 4}, {1, 5}, {2, 6}, {3, 7}};
    const agent::SymmetryOverlay::Mark* hovered = nullptr;
    f32                                 hovered_area = 0.f;
    for (const agent::SymmetryOverlay::Mark& mark : o.unmatched) {
        const std::optional<std::array<ImVec2, 8>> c = corners_on_screen(s, origin, mark.box);
        if (!c) continue;
        ImVec2 lo = (*c)[0], hi = (*c)[0];
        for (const ImVec2& p : *c) {
            lo = ImVec2(std::min(lo.x, p.x), std::min(lo.y, p.y));
            hi = ImVec2(std::max(hi.x, p.x), std::max(hi.y, p.y));
        }
        if (hi.x < origin.x || hi.y < origin.y || lo.x > origin.x + image.x || lo.y > origin.y + image.y) continue;
        for (const auto& edge : kEdges) draw->AddLine((*c)[static_cast<std::size_t>(edge[0])], (*c)[static_cast<std::size_t>(edge[1])], tok::accent, 1.5f);
        // The smallest outline under the pointer wins, so an object inside a larger one can be reached.
        const f32 area = (hi.x - lo.x) * (hi.y - lo.y);
        if (io.MousePos.x >= lo.x && io.MousePos.x <= hi.x && io.MousePos.y >= lo.y && io.MousePos.y <= hi.y && (hovered == nullptr || area < hovered_area)) {
            hovered = &mark;
            hovered_area = area;
        }
    }
    if (hovered != nullptr && clicked) {
        const ActorId picked[] = {hovered->id};
        s.controller.select(picked, ui::SelectMode::Replace);
    }

    const std::string label = hovered != nullptr ? mark_text(s, *hovered) : summary(o);
    const ImVec2      at(origin.x + 12.f, origin.y + 12.f);
    const ImVec2      size = ImGui::CalcTextSize(label.c_str());
    draw->AddRectFilled(ImVec2(at.x - 4.f, at.y - 2.f), ImVec2(at.x + size.x + 4.f, at.y + size.y + 2.f), tok::bg_base, 3.f);
    kit::AddText(draw, at, tok::text, kit::text(label.c_str()));
}

// Read by the tests: id, menu, label, shortcut and parity are literals.
const ExtCommandRegistration kSymmetryCheck{{"view.symmetry_check", "View", "Symmetry check", "", "view:an overlay over the viewport; the agent mirrors with the mirror op and reads positions with find",
                                             toggle_overlay, overlay_unavailable, overlay_active}};
const ViewportToolRegistration kSymmetryCheckTool{{"view.symmetry_check", overlay_active, overlay_viewport}};

}  // namespace
}  // namespace echo::shell
