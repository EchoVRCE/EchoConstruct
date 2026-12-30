#pragma once
// "Include volumetric lights in bake" (VOLBAKE): each light-shaft volume (SGVolumetricLightParams, the scene's +56
// table) as an emitter the lightmap bake sees. A volume is an isotropic in-scattering medium whose emission per
// metre is the light-shaft shader's (volumelight.hlsli vl_march / vl_output): colour x intensity x 25/pi x 0.00025
// x its falloff weight. It is split into cells of its hexahedron, each a point light of the cell's emission
// (weight at the cell centre x cell volume) routed InGi, so the direct and GI passes carry it like any baked light.
// The eye-dependent camera fades are runtime-only and are left out.
#include <echo/bakes/bake_types.hpp>
#include <echo/codecs/volumetric_lights.hpp>

#include <span>
#include <vector>

namespace echo::model { struct Document; }

namespace echo::bakes {

inline constexpr f32 kVolumeCellSpacing = 0.5f;     // metres between a volume's emitter cells, before the cap
inline constexpr u32 kVolumeCellsMax = 32;          // per volume
inline constexpr f32 kVolumeEmitterReachMin = 12.f; // metres; a cell's point light reaches max(this, 4 cells)

// The shader's per-point falloff weight (vl_march's last_weight) at world point x; 0 for a degenerate volume.
f32 volume_shaft_weight(const codecs::VolumetricLight&, Vec3 x) noexcept;
// The volumes' emitter cells as BakeLights, rows numbered from first_row on (past the scene's own light rows).
std::vector<BakeLight> volume_emitters(std::span<const codecs::VolumetricLight>, u32 first_row);
// The document's stored scene volumes as emitters; empty when it has no scene or no volume.
std::vector<BakeLight> document_volume_emitters(const model::Document&, u32 first_row);

}  // namespace echo::bakes
