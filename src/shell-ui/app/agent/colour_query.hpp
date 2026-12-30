#pragma once
// Colour filters and texel histograms for the entity registry's colour fields (find's hue ops, texture pixels).
// No controller here, so tests drive it with made-up data.
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include <echo/importers/texture_tint.hpp>

#include "agent/colour_rows.hpp"
#include "agent/entity_registry.hpp"
#include "agent/scene_index.hpp"

namespace echo::agent {

// hue:[lo,hi] | near:{srgb:[r,g,b], tol_deg?:25}, min_sat?, min_val?. E_ARGS on anything else.
Result<ColourFilter> parse_colour_filter(const Json& args);

// Texel counts by HSV bin. Coverage tests each bin's centre, so thresholds are exact to half a bin.
inline constexpr u32 kHueBins = 72, kSatBins = 10, kValBins = 10;
struct HueHistogram {
    std::vector<u32> bins = std::vector<u32>(kHueBins * kSatBins * kValBins);
    u64 texels{};   // the texels counted (non-transparent ones when alpha is coverage)
    u32 width{}, height{};
    void   add(const ColourHsv&);
    double coverage(const ColourFilter&) const;          // share of counted texels that pass, 0..1
    ColourHsv mean_passing(const ColourFilter&) const;   // circular mean hue and mean sat/val of those texels
};
// Whether a map's alpha hides texels in game. The shader takes an emissive map's colour from its rgb (scene.hlsl
// law_emissive); its alpha reaches the screen only on a material with no albedo map that draws blended (unlit_alpha).
bool alpha_hides_texels(bool emissive_map, bool material_has_albedo_map, bool material_draws_blended);
// `linear`: rgba is linear light (an sRGB format decoded); otherwise the stored values are taken as display values.
// `alpha_is_coverage`: texels with zero alpha are left out.
HueHistogram histogram_of(const importers::DecodedMip&, bool linear, bool alpha_is_coverage);

}  // namespace echo::agent
