#pragma once
// set_fields' colour transforms ({"hue_to":deg}, {"hue_shift":deg}, {"sat_scale":k}, {"val_scale":k},
// {"multiply":[r,g,b]}, optionally limited by only_hue). Hue, saturation and value are those find reports: HSV of
// the sRGB colour after an HDR colour is scaled down by its peak, so a transform keeps what it does not name, and
// the peak (glow brighter than 1) is multiplied back in. No controller here: tests drive it directly.
#include <array>
#include <optional>
#include <utility>

#include "agent/json_util.hpp"

namespace echo::agent {

struct ColourTransform {
    std::optional<f32>                hue_to;
    f32                               hue_shift{0}, sat_scale{1}, val_scale{1};
    std::array<f32, 3>                multiply{1, 1, 1};   // linear, per channel
    std::optional<std::pair<f32, f32>> only_hue;          // degrees; lo > hi wraps through 0
    f32                               feather{0};          // degrees outside only_hue over which the change fades out
    f32                               min_sat{0.05f};      // with only_hue: greyer colours have no hue and are left alone
};

// Whether `v` asks for a transform rather than giving an absolute value.
bool is_colour_transform(const Json& v);
// E_ARGS naming the bad key or value.
Result<ColourTransform> parse_colour_transform(const Json& v);
// The new linear colour, or nullopt when only_hue leaves this colour alone.
std::optional<std::array<f32, 3>> apply_colour_transform(const ColourTransform&, const std::array<f32, 3>& linear);

f32 srgb_to_linear_channel(f32 c) noexcept;   // extends the curve above 1
f32 linear_to_srgb_channel(f32 c) noexcept;   // clamps to [0, 1]

}  // namespace echo::agent
