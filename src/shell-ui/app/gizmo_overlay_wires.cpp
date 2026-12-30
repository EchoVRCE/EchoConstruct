// UI_GIZMOS §3.3 shell hook (G3): the faint and highlight wire lists, handed to the renderer only when they change.
#include "gizmo_overlay.hpp"

#include <cstring>
#include <vector>

#include <echo/renderer/preview.hpp>
#include <algorithm>
#include <optional>

#include <ui/gizmo_wires.hpp>

namespace echo::shell {
namespace {

struct WireLists {
    const render::PreviewRenderer*       renderer{};
    const ui::GizmoModel*                model{};
    u64                                  revision{};
    u32                                  categories{};
    bool                                 show_faint{};
    bool                                 faint_built{};
    ui::GizmoWireSources                 sources;
    // What the highlight was built for.
    bool                                 highlight_built{};
    std::vector<ActorId>                 selected_actors;
    std::vector<ui::GizmoRef>            selected;
    std::optional<ui::GizmoRef>          hovered;
    std::vector<render::GizmoWireVertex> faint;
    std::vector<render::GizmoWireVertex> highlight;
    std::vector<render::GizmoWireVertex> next;
};
WireLists g_wires;

bool same(const std::vector<render::GizmoWireVertex>& a, const std::vector<render::GizmoWireVertex>& b) {
    return a.size() == b.size() && (a.empty() || std::memcmp(a.data(), b.data(), a.size() * sizeof a.front()) == 0);
}

}  // namespace

void refresh_gizmo_wire_sources(const model::Document& doc) {
    g_wires.sources = ui::gizmo_wire_sources(doc);
    g_wires.faint_built = false;
    g_wires.highlight_built = false;
}

void clear_gizmo_wires(render::PreviewRenderer& renderer) {
    if (g_wires.renderer == &renderer && g_wires.faint.empty() && g_wires.highlight.empty()) return;
    g_wires.faint.clear();
    g_wires.highlight.clear();
    g_wires.faint_built = false;
    g_wires.highlight_built = false;
    g_wires.renderer = &renderer;
    renderer.set_gizmo_wires(render::GizmoWireList::Faint, {});
    renderer.set_gizmo_wires(render::GizmoWireList::Highlight, {});
}

void publish_gizmo_wires(const GizmoOverlayFrame& frame, render::PreviewRenderer& renderer) {
    if (frame.model == nullptr) return;
    const bool new_target = g_wires.renderer != &renderer;
    const bool moved = g_wires.model != frame.model || g_wires.revision != frame.model->revision();
    g_wires.renderer = &renderer;
    if (new_target || !g_wires.faint_built || moved || g_wires.categories != frame.wires.categories || g_wires.show_faint != frame.wires.show_faint_volumes) {
        g_wires.model = frame.model;
        g_wires.revision = frame.model->revision();
        g_wires.categories = frame.wires.categories;
        g_wires.show_faint = frame.wires.show_faint_volumes;
        ui::build_faint_wires(*frame.model, g_wires.sources, frame.wires, g_wires.next);
        if (new_target || !g_wires.faint_built || !same(g_wires.next, g_wires.faint)) {
            g_wires.faint.swap(g_wires.next);
            renderer.set_gizmo_wires(render::GizmoWireList::Faint, g_wires.faint);
        }
        g_wires.faint_built = true;
    }
    // It follows a drag, which moves the model's revision.
    const ui::GizmoWireState& state = frame.wires;
    if (!new_target && !moved && g_wires.highlight_built && std::ranges::equal(g_wires.selected_actors, state.selected_actors)
        && std::ranges::equal(g_wires.selected, state.selected) && g_wires.hovered == state.hovered) return;
    g_wires.highlight_built = true;
    g_wires.selected_actors.assign(state.selected_actors.begin(), state.selected_actors.end());
    g_wires.selected.assign(state.selected.begin(), state.selected.end());
    g_wires.hovered = state.hovered;
    ui::build_highlight_wires(*frame.model, g_wires.sources, frame.wires, g_wires.next);
    if (new_target || !same(g_wires.next, g_wires.highlight)) {
        g_wires.highlight.swap(g_wires.next);
        renderer.set_gizmo_wires(render::GizmoWireList::Highlight, g_wires.highlight);
    }
}

}  // namespace echo::shell
