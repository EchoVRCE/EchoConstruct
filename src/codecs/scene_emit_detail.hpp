#pragma once
// The light-reference rules emit_scene applies once lights can be deleted, reordered or added (plan §4.2,
// N1). Phase 1 has no light edit, so emit_scene carries +56 as stored; F-SR calls these when it lands.
#include <array>
#include <optional>
#include <span>
#include <vector>

#include <echo/codecs/irradiance_volumes.hpp>
#include <echo/codecs/scene_emit.hpp>
#include <echo_contracts.hpp>

namespace echo::codecs::scene_detail {

inline constexpr u32 kSceneLightRowBytes = 360;
// lower_scene_lights with the verbatim rule (F13) off: every row's pose bytes recomputed from its pose. Tests only:
// it shows which stock rows the rule keeps byte-exact.
Result<SceneLightTable> lower_scene_lights_without_verbatim(const model::Document&);
inline constexpr u32 kDirectionalSlots = 7;
inline constexpr u32 kMaskBits = 32;

// The first sun-flagged directional light, if any.
std::optional<u32> sun_row(std::span<const std::array<u8, kSceneLightRowBytes>> rows);

// old_to_new[i] is the new row of old light row i, nullopt once deleted. With the identity map every
// +56 is left as it is. A type-1 mask is remapped bit by bit; a type-2 index through the map, and one
// whose light was deleted points at `sun`, or with no sun becomes type 1 with mask 0. Each change made
// for a deleted light is reported as Info.
std::vector<Diagnostic> remap_volume_light_refs(std::vector<IrradianceVolume>& volumes,
                                                std::span<const std::optional<u32>> old_to_new,
                                                std::optional<u32> sun);

// Where a new directional light goes: below index 32, so a type-1 mask can name it, ahead of authored
// non-directional rows, with stock rows kept in order. Refuses LIGHT.DIR_SLOTS for an eighth directional
// light and LIGHT.MASK_RANGE when every index below 32 would push a light some type-1 mask names to 32.
struct DirectionalInsert {
    u32                             row{};
    std::vector<std::optional<u32>> old_to_new;   // for remap_volume_light_refs
};
Result<DirectionalInsert> directional_insert(std::span<const std::array<u8, kSceneLightRowBytes>> rows, u32 stock_rows,
                                             std::span<const IrradianceVolume> volumes);

}  // namespace echo::codecs::scene_detail
