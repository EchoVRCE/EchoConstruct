#pragma once
// W2-F5: the box and sphere shapes an object owns on its scene node (a capture volume's zone, a template copy's
// volume), read and edited in world space. Geometry is stored world space at SceneNode::ref_pose, and the export moves
// it rigidly to the owner's pose (G5), so an edit is written back in the ref_pose frame. No ImGui: the card, the
// viewport handles, templates and tool callers all use this.
#include <span>
#include <string>
#include <vector>

#include <echo/persistence/edit_ops.hpp>
#include <ui/lod_zone.hpp>

namespace echo::ui {

// Wire colours per volume kind, 0xAABBGGRR: the box volume cards and the owned-shape handles share them.
inline constexpr u32 kTriggerVolumeColour = 0xFF40C040u;
inline constexpr u32 kCheckpointVolumeColour = 0xFFE0A040u;
inline constexpr u32 kKillVolumeColour = 0xFF4040E0u;

struct OwnedShape {
    u64        key{};
    u8         array{};    // kZoneBoxArray or kZoneSphereArray
    Obb        box{};      // world, at the owner's pose (box only)
    ZoneSphere sphere{};   // world, at the owner's pose (sphere only)
};

// The actor's owned box and sphere shapes in child order; other kinds and short rows are skipped. `out` is reused.
void owned_volume_shapes(const model::Actor&, std::vector<OwnedShape>& out);

// The actor's node with the shape keyed `next.key` set to `next` (world space), as one undoable edit. Refuses when
// the actor owns no such shape, when its kind differs, or when its +872 copy does not hold the row where measured.
Result<persist::AuthoredCommand> author_owned_shape(const model::Actor&, const OwnedShape& next, std::string label);

// The scene node a template of `example` carries: the shapes it owns (lifted from the stored scene when the import
// left them out) and the level root shapes its components name (a capture volume's zone, by carry_root_shapes),
// keys kept; author_add re-mints any key the target already holds. Leaves `tmpl.scene_node` empty when there are none.
Status attach_template_shapes(const model::Document& source, const model::Actor& example, persist::ActorTemplate& tmpl);

}  // namespace echo::ui
