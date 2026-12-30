#pragma once
// VOLLIGHT: the level's volumetric lights (SGVolumetricLightParams, light-shaft volumes) in the Hierarchy, the
// Inspector and the viewport, where each draws as its hexahedron's wireframe.
#include <functional>
#include <optional>
#include <utility>

#include <imgui.h>
#include <echo/codecs/volumetric_lights.hpp>

namespace echo::shell {
struct Shell;

std::optional<u32> selected_volumetric_light(Shell&);
// The Hierarchy's "Volumetric lights (N)" group: clipped rows, a right-click menu per row and on the header.
void draw_volumetric_lights_group(Shell&, float row_height);
void draw_volumetric_light_card(Shell&);
// Every volume's 12 edges over the viewport image (with the layer), the selected one highlighted, and each volume's
// badge while the shafts or the layer show; nothing in Game View.
void draw_volumetric_wires(Shell&, ImVec2 image_origin, ImVec2 image_size);
// A row drawn where a drag has it instead of where the document has it; nullopt ends the preview.
void preview_volumetric_light(std::optional<std::pair<u32, codecs::VolumetricLight>>);
void delete_selected_volumetric_light(Shell&);
void duplicate_selected_volumetric_light(Shell&);
void select_volumetric_light(Shell&, u32 row);
std::optional<Aabb> selected_volumetric_light_bounds(Shell&);

// VOLSEL: each volume's badge at its centre, drawn with View > "Volumetric lights" (the shafts) or "Volumetric light
// volumes" (the wireframes) on. Positions are this frame's once draw_volumetric_wires ran, in image pixels.
struct VolumeBadgeHit {
    u32  row{};
    Vec3 centre;
};
// The badge holding `image_pixel`, the nearest centre when badges overlap; only badges `shown` accepts, if given.
std::optional<VolumeBadgeHit> volumetric_badge_at(ImVec2 image_pixel, const std::function<bool(Vec3 centre)>& shown = {});
// The lowest row whose badge centre lies in the box, with the wireframe layer on; a box takes one volume, as it takes one probe.
std::optional<u32> volumetric_light_in_box(ImVec2 lo, ImVec2 hi);

// --volsel-mutant (must-fails): the Inspector skips the card, Escape ignores a scene-object selection, a badge
// click is ignored, or a badge wins over a nearer mesh.
enum class VolselMutant : u8 { None, NoCard, NoEscape, NoBadgePick, BadgeOverGeometry };
VolselMutant volsel_mutant();

}  // namespace echo::shell
