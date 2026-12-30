#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <optional>

#include <echo/bakes/colour_sources.hpp>
#include <echo/foundation/work_counters.hpp>

// The one conversion every script colour control uses (Look card, Materials panel, agent): a script colour is
// stored as the linear rgb the game applies, and a picker shows the sRGB colour the screen makes of it.
namespace echo::bakes {

// Exact piecewise sRGB, both ways. Above 1 the curve continues, so a stored value above 1 survives a round trip.
inline f32 display_of_linear(f32 linear) noexcept {
    const f32 c = std::max(linear, 0.f);
    return c <= 0.0031308f ? c * 12.92f : 1.055f * std::pow(c, 1.f / 2.4f) - 0.055f;
}
inline f32 linear_of_display(f32 display) noexcept {
    const f32 c = std::max(display, 0.f);
    if (perf::mutant("script_pick_gamma22")) return std::pow(c, 2.2f);
    return c <= 0.04045f ? c / 12.92f : std::pow((c + 0.055f) / 1.055f, 2.4f);
}

// What the Look card shows for a linear script colour. `display` is the colour on screen; `brightness` is the
// largest linear channel. Only when that is above 1 (which no screen colour reaches) is `display` the colour at
// full value, with `brightness` carrying the rest.
struct ScriptColourView {
    std::array<f32, 3> display{};
    f32                brightness{};
};
inline ScriptColourView script_colour_view(const std::array<f32, 4>& linear) noexcept {
    ScriptColourView view;
    view.brightness = std::max({linear[0], linear[1], linear[2], 0.f});
    const f32 over = std::max(view.brightness, 1.f);
    for (std::size_t k = 0; k < 3; ++k) view.display[k] = display_of_linear(linear[k] / over);
    return view;
}

// A pick is the colour itself: hue, saturation and value all come from it, and nothing of the colour it
// replaces (its brightness included) survives.
inline std::array<f32, 3> script_colour_of_pick(const std::array<f32, 3>& display) noexcept {
    return {linear_of_display(std::min(display[0], 1.f)), linear_of_display(std::min(display[1], 1.f)),
            linear_of_display(std::min(display[2], 1.f))};
}

// The Brightness slider: the same hue with its largest linear channel at `brightness`. Black has no hue and
// becomes grey. The brightness the colour already has gives the colour back bit for bit.
inline std::array<f32, 3> script_colour_at_brightness(const std::array<f32, 4>& linear, f32 brightness) noexcept {
    const f32 now = std::max({linear[0], linear[1], linear[2], 0.f});
    const f32 next = std::max(brightness, 0.f);
    if (!(now > 0.f)) return {next, next, next};
    if (next == now) return {linear[0], linear[1], linear[2]};
    const f32 scale = next / now;
    return {std::max(linear[0], 0.f) * scale, std::max(linear[1], 0.f) * scale, std::max(linear[2], 0.f) * scale};
}

// A variable's stored rgb for the linear colour the game should apply. A Linear variable holds it as is. A
// Gamma variable holds what the game's vertex shader raises to 2.2 (the engine's law, not a display curve),
// and the editor reads that law clamped at 1, so it cannot hold a linear value above 1: nullopt.
inline std::optional<std::array<f32, 3>> script_stored_of_linear(ScriptColourSpace space, const std::array<f32, 3>& linear) noexcept {
    if (space == ScriptColourSpace::Linear) return linear;
    std::array<f32, 3> stored{};
    for (std::size_t k = 0; k < 3; ++k) {
        if (linear[k] > 1.f) return std::nullopt;
        stored[k] = std::pow(std::max(linear[k], 0.f), 1.f / 2.2f);
    }
    return stored;
}

// Whether a write would leave the stored colour as it is: equal to within the round-off of one display round trip.
inline bool script_colour_unchanged(const std::array<f32, 4>& stored, const std::array<f32, 3>& next) noexcept {
    for (std::size_t k = 0; k < 3; ++k)
        if (!(std::fabs(stored[k] - next[k]) <= 2e-6f * std::max(1.f, std::fabs(stored[k])))) return false;
    return true;
}

// The sRGB colour a picker shows for one of an object's own colour sources. A script colour shows as the
// screen draws it. A prop's tint or vertex colour is stored as the value the game raises to 2.2, so the
// picker shows that stored value.
inline std::array<f32, 3> picker_colour(const ColourSource& source) noexcept {
    if (source.kind == ColourSourceKind::ScriptTeam) return script_colour_view(source.value).display;
    std::array<f32, 3> shown{};
    for (std::size_t k = 0; k < 3; ++k) shown[k] = std::pow(std::max(source.value[k], 0.f), 1.f / 2.2f);
    return shown;
}

}  // namespace echo::bakes
