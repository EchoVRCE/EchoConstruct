#pragma once
// UI_GIZMOS §5.3-§5.5 (G1): where each gizmo icon lands this frame. Project, filter, fade and cluster, with no
// ImGui, so the origin-pile bound (S2) is tested without a window. GizmoOverlay draws and hit-tests the result.
#include <span>
#include <vector>

#include <echo/renderer/camera.hpp>
#include <ui/gizmo_cluster.hpp>
#include <ui/gizmo_model.hpp>

namespace echo::render {
struct SceneData;
}

namespace echo::ui {

enum GizmoItemFlag : u8 {
    kGizmoSelected = 1u << 0,
    kGizmoHidden   = 1u << 1,
    kGizmoBehind   = 1u << 2,   // something stands in front of it: not drawn, but listed in GizmoLayout::to_probe
};

struct GizmoLayoutParams {
    render::Mat4 view_proj{};
    Vec3         eye{};
    f32          width{}, height{};   // image pixels
    f32          px{1.f};             // UI scale x Icon size: multiplies every pixel measure of §5.3 and §5.5
    f32          distance{1.f};       // the Gizmo distance setting: scales every fade start and end
    u32          categories{(1u << kGizmoCategoryCount) - 1};
    f32          cluster_px{16.f};    // §5.5 R before scaling; 0 makes every item its own mark (the S2 must-fail)
    bool         own_fade{false};     // owner-placed items fade with distance too, by their style's full ramp
};

struct GizmoMark {
    u32  anchor{};          // item index
    u32  first{}, count{};  // members in GizmoLayout::members, anchor first
    f32  x{}, y{};          // image pixels
    f32  radius{};          // backplate radius in pixels
    f32  alpha{};
    f32  depth{};
    bool selected{};
};

struct GizmoLayout {
    std::vector<GizmoMark> marks;       // draw order: far to near, selected last
    std::vector<u32>       members;
    std::vector<f32>       alpha;       // per item; 0 when not drawn this frame
    std::vector<Vec3>      positions;   // per item, world: the live pose when the item follows a placement
    u32                    survivors{};   // items past filter, cull and fade; the marks' counts sum to it
    std::vector<u32>       to_probe;      // the survivors and the kGizmoBehind items that would be among them

    std::vector<Vec3>         screen;   // scratch, kept for its capacity: per item x, y and clip w
    std::vector<ClusterInput> inputs;
    ClusterResult             clusters;
    GizmoClusterer            clusterer;
};

// ShapeGroup items draw wires only (G3), and ownerless lights are drawn and picked by the light tool.
bool gizmo_draws_icon(const GizmoItem&) noexcept;
f32  gizmo_fade(const GizmoItem&, f32 distance_m, f32 distance_scale) noexcept;   // §5.4 ramps, no floors
f32  gizmo_backplate_px(GizmoTier) noexcept;

// `flags` is per item (GizmoItemFlag) or empty. `live` supplies the actors' current world poses.
void layout_gizmos(const GizmoModel&, const render::SceneData* live, std::span<const u8> flags,
                   const GizmoLayoutParams&, GizmoLayout&);
// Indices into layout.marks whose hit circle (backplate + 1 px) holds (x, y), top-most first.
void gizmo_marks_under(const GizmoLayout&, f32 x, f32 y, f32 px, std::vector<u32>& out);
// Part icons (GizmoItem::component) drawn this frame whose centre lies in the box (image pixels): a box select
// takes their actors. An icon the layout dropped (category off, hidden, faded, culled) is never in the box.
void gizmo_part_items_in_box(const GizmoModel&, const GizmoLayout&, f32 lo_x, f32 lo_y, f32 hi_x, f32 hi_y,
                             std::vector<u32>& out);
void set_part_category_guard(bool on);   // test mutants only: off lets part icons ignore the category toggles

}  // namespace echo::ui
