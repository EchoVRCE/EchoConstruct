#pragma once
// UI_GIZMOS §3.3 (G3, frozen) and §6: real-size wire shapes for volumes, goals, spawns and the lights of selected
// owner actors, as world-space line lists for PreviewRenderer::set_gizmo_wires. Pure: no ImGui, no GPU.
#include <optional>
#include <span>
#include <vector>

#include <echo/renderer/preview.hpp>
#include <ui/gizmo_model.hpp>

namespace echo::model {
struct Document;
}

namespace echo::ui {

struct GizmoWireState { std::span<const GizmoRef> selected; std::span<const ActorId> selected_actors;
                        std::optional<GizmoRef> hovered; u32 categories; bool show_faint_volumes; };

// Boxes the model does not carry, read from the Document at the actor's current pose, the way the export
// carries them (PlacementPoses::derive_record): each goal's goalbox (CR15FlagBaseCR) and each CLevelAABBCR.
struct GizmoWireBox { ActorId actor{}; Obb box; u32 tint{}; };   // goals: the team colour (a goal is a mesh actor, no item)
struct GizmoWireSources {
    std::vector<GizmoWireBox> goals;
    std::vector<GizmoWireBox> level_bounds;
};
GizmoWireSources gizmo_wire_sources(const model::Document&);

// §6 alphas.
inline constexpr f32 kWireFaintVolumeAlpha = 0.30f;
inline constexpr f32 kWireFaintSpawnAlpha = 0.6f;
inline constexpr f32 kWireHighlightAlpha = 0.95f;
inline constexpr f32 kWireLightAlpha = 0.9f;
inline constexpr f32 kWireLightFadeRangeAlpha = 0.4f;
// The spawn mark: a disc the size of a standing player's footprint, and an arrow along the facing.
inline constexpr f32 kSpawnDiscMetres = 0.5f;
inline constexpr f32 kSpawnArrowMetres = 1.0f;
// §5.1: volume wires fade between these, times the Gizmo distance setting.
inline constexpr f32 kWireFadeStartMetres = 60.f;
inline constexpr f32 kWireFadeEndMetres = 200.f;

// Faint: every unselected shape, goal box and spawn of a visible category (owner-placed ones whatever the
// toggles). Rebuilt when the model or the toggles change.
void build_faint_wires(const GizmoModel&, const GizmoWireSources&, const GizmoWireState&, std::vector<render::GizmoWireVertex>& out);
// Highlight: the selected and hovered refs and actors, and the lights selected owner actors carry (lights_of;
// selected ownerless lights are the light tool's to draw). Rebuilt when the selection or the hover changes.
void build_highlight_wires(const GizmoModel&, const GizmoWireSources&, const GizmoWireState&,
                           std::vector<render::GizmoWireVertex>& out);
// The frozen forms: the model's own shapes, spawns and lights, without the Document's boxes.
void build_faint_wires(const GizmoModel&, const GizmoWireState&, std::vector<render::GizmoWireVertex>& out);
void build_highlight_wires(const GizmoModel&, const GizmoWireState&, std::vector<render::GizmoWireVertex>& out);

// One shape's wire from its packed SShapeLists row (GizmoShape::array, ::geometry): point → a 0.25 m cross,
// line [I] → its length from its position along the row's local +Z, sphere → three great circles,
// box → its 12 edges, spline → its sample polyline (control points when it has none). False when the row is
// short, not finite, or of an array this cannot draw (convex hulls).
bool append_shape_wire(u8 array, std::span<const u8> geometry, u32 rgba, u32 flags, std::vector<render::GizmoWireVertex>& out);
// An oriented box's 12 edges.
void append_box_wire(const Obb&, u32 rgba, u32 flags, std::vector<render::GizmoWireVertex>& out);
// A light's range wires (light_wires: sphere, cone or arrow) at `alpha`, and its fade range dashed at
// kWireLightFadeRangeAlpha when that differs from the range.
void append_light_wire(const GizmoLight&, f32 alpha, std::vector<render::GizmoWireVertex>& out);

}  // namespace echo::ui
