#include "agent/colour_transform.hpp"

#include <algorithm>
#include <cmath>
#include <string>

#include "agent/colour_rows.hpp"

namespace echo::agent {
namespace {

constexpr std::string_view kKeys = "hue_to, hue_shift, sat_scale, val_scale, multiply, only_hue, feather, min_sat";

Result<ColourTransform> bad(const std::string& why) {
    return Result<ColourTransform>(std::vector<Diagnostic>{agent_error("E_ARGS", "set_fields colour transform: " + why, std::string("Keys: ") + std::string(kKeys) + ".")});
}

f32 wrap_degrees(f32 h) {
    h = std::fmod(h, 360.0f);
    return h < 0.0f ? h + 360.0f : h;
}

// Signed shortest turn from a to b, in (-180, 180].
f32 turn(f32 a, f32 b) {
    f32 d = wrap_degrees(b - a);
    return d > 180.0f ? d - 360.0f : d;
}

// How far `h` lies outside [lo, hi] (wrapping when lo > hi), in degrees; 0 inside.
f32 outside_by(f32 h, f32 lo, f32 hi) {
    const bool inside = lo <= hi ? h >= lo && h <= hi : h >= lo || h <= hi;
    if (inside) return 0.0f;
    return std::min(std::fabs(turn(h, lo)), std::fabs(turn(h, hi)));
}

std::array<f32, 3> srgb_of_hsv(f32 h, f32 s, f32 v) {
    const f32 sector = wrap_degrees(h) / 60.0f;
    const int i = static_cast<int>(sector) % 6;
    const f32 f = sector - std::floor(sector);
    const f32 p = v * (1 - s), q = v * (1 - s * f), t = v * (1 - s * (1 - f));
    switch (i) {
    case 0: return {v, t, p};
    case 1: return {q, v, p};
    case 2: return {p, v, t};
    case 3: return {p, q, v};
    case 4: return {t, p, v};
    default: return {v, p, q};
    }
}

bool finite_number(const Json& j) { return j.is_number() && std::isfinite(j.as_number()); }

}  // namespace

f32 srgb_to_linear_channel(f32 c) noexcept { return c <= 0.04045f ? c / 12.92f : std::pow((c + 0.055f) / 1.055f, 2.4f); }
f32 linear_to_srgb_channel(f32 c) noexcept {
    c = std::clamp(c, 0.0f, 1.0f);
    return c <= 0.0031308f ? c * 12.92f : 1.055f * std::pow(c, 1.0f / 2.4f) - 0.055f;
}

bool is_colour_transform(const Json& v) {
    if (!v.is_object()) return false;
    for (const char* key : {"hue_to", "hue_shift", "sat_scale", "val_scale", "multiply"})
        if (v.find(key)) return true;
    return false;
}

Result<ColourTransform> parse_colour_transform(const Json& v) {
    ColourTransform t;
    for (std::size_t i = 0; i < v.keys().size(); ++i) {
        const std::string& key = v.keys()[i];
        const Json&        x   = v.items()[i];
        if (key == "hue_to" || key == "hue_shift" || key == "feather") {
            if (!finite_number(x)) return bad(key + " takes degrees");
            if (key == "hue_to") t.hue_to = wrap_degrees(static_cast<f32>(x.as_number()));
            else if (key == "hue_shift") t.hue_shift = static_cast<f32>(x.as_number());
            else if (x.as_number() < 0 || x.as_number() > 180) return bad("feather takes 0..180 degrees");
            else t.feather = static_cast<f32>(x.as_number());
        } else if (key == "sat_scale" || key == "val_scale") {
            if (!finite_number(x) || x.as_number() < 0) return bad(key + " takes a factor of 0 or more");
            (key == "sat_scale" ? t.sat_scale : t.val_scale) = static_cast<f32>(x.as_number());
        } else if (key == "min_sat") {
            if (!finite_number(x) || x.as_number() < 0 || x.as_number() > 1) return bad("min_sat takes 0..1");
            t.min_sat = static_cast<f32>(x.as_number());
        } else if (key == "multiply") {
            if (!x.is_array() || x.size() != 3) return bad("multiply takes [r,g,b] linear factors");
            for (std::size_t k = 0; k < 3; ++k) {
                if (!finite_number(x[k]) || x[k].as_number() < 0) return bad("multiply takes [r,g,b] factors of 0 or more");
                t.multiply[k] = static_cast<f32>(x[k].as_number());
            }
        } else if (key == "only_hue") {
            if (!x.is_array() || x.size() != 2 || !finite_number(x[std::size_t{0}]) || !finite_number(x[1])) return bad("only_hue takes [lo,hi] degrees");
            t.only_hue = std::pair{wrap_degrees(static_cast<f32>(x[std::size_t{0}].as_number())), wrap_degrees(static_cast<f32>(x[1].as_number()))};
        } else {
            return bad("unknown key \"" + key + "\"");
        }
    }
    if (!is_colour_transform(v)) return bad("give at least one of hue_to, hue_shift, sat_scale, val_scale, multiply");
    return t;
}

std::optional<std::array<f32, 3>> apply_colour_transform(const ColourTransform& t, const std::array<f32, 3>& linear) {
    const f32 peak  = std::max({linear[0], linear[1], linear[2]});
    f32       scale = peak > 1.0f ? peak : 1.0f;
    const ColourHsv was = hsv_of_srgb({linear_to_srgb_channel(linear[0] / scale), linear_to_srgb_channel(linear[1] / scale), linear_to_srgb_channel(linear[2] / scale)});

    f32 weight = 1.0f;
    if (t.only_hue) {
        if (was.sat < t.min_sat) return std::nullopt;
        const f32 off = outside_by(was.hue, t.only_hue->first, t.only_hue->second);
        weight = off == 0.0f ? 1.0f : off < t.feather ? 1.0f - off / t.feather : 0.0f;
        if (weight <= 0.0f) return std::nullopt;
    }
    const f32 hue = wrap_degrees((t.hue_to ? *t.hue_to : was.hue) + t.hue_shift);
    f32 h = wrap_degrees(was.hue + weight * turn(was.hue, hue));
    f32 s = was.sat + weight * (std::clamp(was.sat * t.sat_scale, 0.0f, 1.0f) - was.sat);
    f32 v = was.val + weight * (was.val * t.val_scale - was.val);
    if (v > 1.0f) {   // brighter than display white: the excess goes into the HDR peak
        scale *= srgb_to_linear_channel(v);
        v = 1.0f;
    }
    if (s <= 0.0f) h = 0.0f;
    const std::array<f32, 3> srgb = srgb_of_hsv(h, s, v);
    std::array<f32, 3> out{};
    for (std::size_t k = 0; k < 3; ++k) out[k] = srgb_to_linear_channel(srgb[k]) * scale * (1.0f + weight * (t.multiply[k] - 1.0f));
    return out;
}

}  // namespace echo::agent
