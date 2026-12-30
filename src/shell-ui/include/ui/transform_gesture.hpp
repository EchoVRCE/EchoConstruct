#pragma once

// The viewport tools with no UI framework in them: the gizmo's matrix convention, the drag gesture
// that both the ImGuizmo handles and `--bench drag` drive, click-pick and frame-selection bounds.

#include <array>
#include <functional>
#include <iosfwd>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include <echo/renderer/preview.hpp>
#include <ui/controller.hpp>

namespace echo::ui {

enum class GizmoTool : u8 { Move, Rotate, Scale };

// ImGuizmo's layout: 16 floats acting on row vectors, translation in elements 12..14. It is the
// transpose of render::Mat4, which acts on column vectors.
using GizmoMatrix = std::array<f32, 16>;

GizmoMatrix gizmo_matrix(const Transform&) noexcept;
GizmoMatrix gizmo_matrix(const render::Mat4&) noexcept;

// Reads back only the component `tool` edits and keeps `start`'s exact bits for the others, so a
// move never nudges rotation or scale by float noise. Signs of scale follow `start`.
Transform transform_from_gizmo(const GizmoMatrix&, const Transform& start, GizmoTool) noexcept;

// Ctrl toggles the clicked actor, Shift adds it, a plain click replaces the selection.
SelectMode click_select_mode(bool ctrl, bool shift) noexcept;

// One gizmo drag. The gizmo sits on `pivot`; every dragged root moves by the pivot's delta, the
// same rule the controller applies to descendants, and mouse-up commits it as one gesture.
class TransformGesture {
public:
    bool   begin(EditorController&, std::span<const ActorId> selection, ActorId pivot);
    void   update(EditorController&, const Transform& pivot_now);
    Status commit(EditorController&);
    void   cancel(EditorController&);

    bool             active() const noexcept { return active_; }
    ActorId          pivot() const noexcept { return pivot_; }
    const Transform& pivot_start() const noexcept { return pivot_start_; }
    const Transform& pivot_now() const noexcept { return pivot_now_; }

private:
    bool                                       active_{};
    ActorId                                    pivot_{};
    Transform                                  pivot_start_{};
    Transform                                  pivot_now_{};
    std::vector<std::pair<ActorId, Transform>> roots_;   // each dragged root and its start
};

std::optional<Transform> actor_transform(const EditorController&, ActorId);

// The nearest actor under pixel (x, y) of a width x height view that `skip` does not reject (the
// Hierarchy's hidden and locked actors): a rejected hit is stepped past and the ray cast again.
std::optional<ActorId> pick_actor(const render::PreviewRenderer&, const render::FlyCamera&, f32 x, f32 y,
                                  u32 width, u32 height, const std::function<bool(ActorId)>& skip = {});
// The same pick, keeping the whole hit: its placement names the row drawn there.
std::optional<render::PickHit> pick_hit(const render::PreviewRenderer&, const render::FlyCamera&, f32 x, f32 y,
                                        u32 width, u32 height, const std::function<bool(ActorId)>& skip = {});
// The component row a placement draws, as the StaticStrip ref a part pick selects; nullopt for a
// marker or a placement the scene does not hold.
std::optional<SceneObjectRef> part_of_placement(const render::SceneData&, u32 placement);

// Routes edits to the renderer incrementally: drag previews to set_instance_world, deltas to
// apply_deltas, the selection to set_selection; `changed` runs after each so the view redraws. A
// batch holding a Reset is left to the caller, which reloads the level's meshes. Nothing is routed while `held`
// says so; the caller reloads the scene afterwards.
void connect_renderer(EditorController&, render::PreviewRenderer&, std::function<void()> changed, std::function<bool()> held = [] { return false; });

// World bounds of every drawn placement of the selected actors; nullopt when none is drawn.
// `screens` is the box of the in-world screens they show, which are no placements.
std::optional<Aabb> selection_bounds(const render::LiveScene&, const Selection&, const std::optional<Aabb>& screens = {});
std::optional<Aabb> actor_bounds(const render::LiveScene&, ActorId, const std::optional<Aabb>& screens = {});

// Pick, multi-select, drag, commit, undo and cancel against a real renderer; returns failures.
int viewport_tools_selftest(const HeadlessOptions&, std::ostream&);

}  // namespace echo::ui
