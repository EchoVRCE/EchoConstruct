#include "agent/colour_query.hpp"

#include <algorithm>
#include <cmath>
#include <numbers>

namespace echo::agent {
namespace {

Result<ColourFilter> filter_error(std::string message) {
    return Result<ColourFilter>(std::vector<Diagnostic>{agent_error("E_ARGS", "colour: " + std::move(message), {})});
}

std::size_t bin_index(u32 h, u32 s, u32 v) noexcept { return (std::size_t(h) * kSatBins + s) * kValBins + v; }

ColourHsv bin_centre(u32 h, u32 s, u32 v) noexcept {
    return {(h + 0.5f) * 360.0f / kHueBins, (s + 0.5f) / kSatBins, (v + 0.5f) / kValBins};
}

}  // namespace

Result<ColourFilter> parse_colour_filter(const Json& args) {
    ColourFilter f;
    const Json& hue = args["hue"];
    const Json& near = args["near"];
    if (hue.is_array() == near.is_object()) return filter_error("give exactly one of hue:[lo,hi] (degrees) or near:{srgb:[r,g,b], tol_deg?}");
    if (hue.is_array()) {
        if (hue.size() != 2 || !hue[std::size_t{0}].is_number() || !hue[1].is_number()) return filter_error("hue is [lo,hi] in degrees");
        f.hue_lo = static_cast<f32>(hue[std::size_t{0}].as_number());
        f.hue_hi = static_cast<f32>(hue[1].as_number());
        if (!(f.hue_lo >= 0 && f.hue_lo <= 360 && f.hue_hi >= 0 && f.hue_hi <= 360)) return filter_error("hue bounds must be within 0..360");
    } else {
        const Json& srgb = near["srgb"];
        if (!srgb.is_array() || srgb.size() != 3) return filter_error("near.srgb is [r,g,b] in 0..1");
        std::array<f32, 3> c{};
        for (std::size_t i = 0; i < 3; ++i) {
            if (!srgb[i].is_number()) return filter_error("near.srgb is [r,g,b] in 0..1");
            c[i] = static_cast<f32>(srgb[i].as_number());
        }
        const f32 tol = static_cast<f32>(near["tol_deg"].as_number(25.0));
        if (!(tol > 0 && tol <= 180)) return filter_error("near.tol_deg must be within (0, 180]");
        const f32 centre = hsv_of_srgb(c).hue;
        f.hue_lo = std::fmod(centre - tol + 360.0f, 360.0f);
        f.hue_hi = std::fmod(centre + tol, 360.0f);
        if (tol >= 180) f.hue_lo = 0, f.hue_hi = 360;
    }
    f.min_sat = static_cast<f32>(args["min_sat"].as_number(f.min_sat));
    f.min_val = static_cast<f32>(args["min_val"].as_number(f.min_val));
    if (!(f.min_sat >= 0 && f.min_sat <= 1 && f.min_val >= 0 && f.min_val <= 1)) return filter_error("min_sat and min_val must be within 0..1");
    return Result<ColourFilter>(f);
}

void HueHistogram::add(const ColourHsv& c) {
    const u32 h = std::min(kHueBins - 1, static_cast<u32>(c.hue / 360.0f * kHueBins));
    const u32 s = std::min(kSatBins - 1, static_cast<u32>(c.sat * kSatBins));
    const u32 v = std::min(kValBins - 1, static_cast<u32>(c.val * kValBins));
    ++bins[bin_index(h, s, v)];
    ++texels;
}

double HueHistogram::coverage(const ColourFilter& f) const {
    if (texels == 0) return 0.0;
    u64 passing = 0;
    for (u32 h = 0; h < kHueBins; ++h)
        for (u32 s = 0; s < kSatBins; ++s)
            for (u32 v = 0; v < kValBins; ++v)
                if (const u32 n = bins[bin_index(h, s, v)]; n != 0 && f.matches(bin_centre(h, s, v))) passing += n;
    return double(passing) / double(texels);
}

ColourHsv HueHistogram::mean_passing(const ColourFilter& f) const {
    double x = 0, y = 0, sat = 0, val = 0, count = 0;
    for (u32 h = 0; h < kHueBins; ++h)
        for (u32 s = 0; s < kSatBins; ++s)
            for (u32 v = 0; v < kValBins; ++v) {
                const u32 n = bins[bin_index(h, s, v)];
                const ColourHsv c = bin_centre(h, s, v);
                if (n == 0 || !f.matches(c)) continue;
                const double angle = c.hue * std::numbers::pi / 180.0;
                x += n * std::cos(angle), y += n * std::sin(angle), sat += n * c.sat, val += n * c.val, count += n;
            }
    if (count == 0) return {};
    double hue = std::atan2(y, x) * 180.0 / std::numbers::pi;
    if (hue < 0) hue += 360.0;
    return {static_cast<f32>(hue), static_cast<f32>(sat / count), static_cast<f32>(val / count)};
}

bool alpha_hides_texels(bool emissive_map, bool material_has_albedo_map, bool material_draws_blended) {
    return !emissive_map || (!material_has_albedo_map && material_draws_blended);
}

HueHistogram histogram_of(const importers::DecodedMip& mip, bool linear, bool alpha_is_coverage) {
    HueHistogram out;
    out.width = mip.width, out.height = mip.height;
    for (std::size_t i = 0; i + 3 < mip.rgba.size(); i += 4) {
        if (alpha_is_coverage && mip.rgba[i + 3] < 0.5f / 255.0f) continue;
        const std::array<f32, 3> c{mip.rgba[i], mip.rgba[i + 1], mip.rgba[i + 2]};
        out.add(linear ? hsv_of_linear(c) : hsv_of_srgb(c));
    }
    return out;
}

}  // namespace echo::agent
