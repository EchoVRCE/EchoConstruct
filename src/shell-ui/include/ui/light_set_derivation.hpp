#pragma once
// BAKE_LIGHTS_AUTHORING §5.9 and §12.11, frozen by LS0; packet DG builds light_set_derivation.cpp. The GPU half
// of the light-set fit: the second stage of fit_level_lighting on the same DxrBaker and device, under the same
// guards (machine mutex, exclusive_jobs, PhaseScope("light set"), fence waits that give up on a lost device).
// Cancel or a lost device refuses and applies nothing.
#include <optional>
#include <span>
#include <string>
#include <vector>

#include <ui/derived_light_set.hpp>
#include <ui/lighting_derivation.hpp>

namespace echo::ui {

// One emissive material as A4 sees it: from the material scan BEFORE the gather's emitter filters, so canvases,
// blend 1/8 emitters and the dashed bars are present even when the bake drops them.
struct EmitterEntry {
    std::string        name;
    Rgb                emission{};
    Vec3               aabb_min{}, aabb_max{};   // its emissive surfaces, world
    std::optional<u32> gathered;                 // index in LightFitLevel::materials; nullopt: the gather drops it
};
std::vector<EmitterEntry> emitter_catalogue(const LightFitLevel&);

// One full-bounce column per light (each alone: Baked only, white, intensity 1, at `bounces`), 3 floats per
// LightFitLevel sample, through the tiled bake_fit_source path.
Result<std::vector<bakes::LsColumn>> bake_fit_lights(render::bake::DxrBaker&, LightFitLevel&,
                                                     std::span<const bakes::BakeLight>, u32 bounces, u32 samples,
                                                     FitProgress* progress = nullptr);
// Samples (positions, texel areas, decoded slices), both folds, DF's fit and acceptance, the row refit decision
// (F12). Nothing is applied here.
Result<DerivedLightSet> derive_light_set(render::bake::DxrBaker&, LightFitLevel&, const LevelFit&,
                                         FitProgress* progress = nullptr);

}  // namespace echo::ui
