// SceneLight -> BakeLight, and the PC forward shader's punctual law.
#include <algorithm>
#include <cmath>
#include <cstring>
#include <string>

#include <echo/bakes/bake_types.hpp>
#include <echo/codecs/scene_resource.hpp>

namespace echo::bakes {
namespace {

f32 saturate(f32 x) noexcept { return std::clamp(x, 0.f, 1.f); }

// The shader divides by a packed width that may be zero; x/0 then saturates to 1 when x > 0 and to
// 0 otherwise (0/0 is NaN, which DXIL's saturate and FMax both turn into 0).
f32 saturate_ratio(f32 x, f32 width) noexcept {
    if (width == 0.f) return x > 0.f ? 1.f : 0.f;
    return saturate(x / width);
}

// SGForwardLight's faderangeoffset: fade_range^-n, or fade_range itself when n == 0.
f32 fade_offset(const BakeLight& l) noexcept {
    return l.atten_exponent == 0.f ? l.fade_range : 1.f / std::pow(l.fade_range, l.atten_exponent);
}

f32 distance_term(f32 inverse_power, f32 offset) noexcept { return std::min(inverse_power - offset, 1.0e4f); }

// The baked-spot profile, fitted once to the stock lightmaps: kBakedSpotGain x the runtime
// cone's own flux, spread as cos^kBakedSpotExponent over the forward hemisphere instead of the runtime smoothstep.
// Joint fit on lobby_b2 (16 ring spots) and fission_pantheon (3); the only levels whose baked spots light texels
// that their own light dominates.
constexpr f32 kBakedSpotExponent = 1.f;
constexpr f32 kBakedSpotGain = 2.46f;

// The runtime cone's flux over the forward hemisphere, per 2 pi: the integral of its smoothstep over cos_axis in [0, 1].
f32 runtime_cone_flux(const BakeLight& l) noexcept {
    const f32 lo = std::max(l.cone_cos_outer, 0.f);
    const f32 hi = std::clamp(l.cone_cos_inner, lo, 1.f);
    const f32 width = l.cone_cos_inner - l.cone_cos_outer;
    f32 ramp = 0.f;
    if (width > 0.f) {
        const auto integral = [](f32 s) { return s * s * s * s * (s * (s - 3.f) + 2.5f); };   // of 6s^5 - 15s^4 + 10s^3
        const auto at = [&](f32 c) { return saturate((c - l.cone_cos_outer) / width); };
        ramp = width * (integral(at(hi)) - integral(at(lo)));
    }
    return ramp + (1.f - hi);
}

}  // namespace

Result<BakeLight> bake_light(const codecs::SceneLight& s, u32 row, const LightAssignment& assignment) {
    if (s.kind > static_cast<u32>(LightKind::Directional)) {
        Diagnostic d;
        d.code = "bake.light_kind";
        d.message = "Scene light " + std::to_string(row) + " has kind " + std::to_string(s.kind)
                    + "; the engine knows 0 point, 1 spot and 2 directional.";
        d.subject = "CGSceneResourceWin10";
        return Result<BakeLight>(std::vector<Diagnostic>{std::move(d)});
    }
    BakeLight l;
    l.row = row;
    l.kind = static_cast<LightKind>(s.kind);
    l.flags = s.flags;
    l.position = s.position;
    l.direction = s.direction;
    l.colour = Rgb{s.colour.x, s.colour.y, s.colour.z};
    l.intensity = s.intensity;
    l.range = s.range;
    l.cone = l.kind == LightKind::Spot ? 0.5f * s.cone : 0.f;
    l.usage = s.usage;
    l.rule = rule_for(assignment, row, l.kind, s.flags, s.usage);
    l.fade_range = s.fade_range;
    l.atten_exponent = s.atten_exponent;
    l.cone_cos_inner = s.cone_cos_inner;
    l.cone_cos_outer = s.cone_cos_outer;
    l.spot_falloff = s.falloff;
    l.offset_start = s.offset_start;
    l.offset_dist = s.offset_dist;
    l.filter_size = s.filter_size;
    l.shadow_mask = s.shadow_mask;
    l.light_mask = s.light_mask;
    return l;
}

u32 directional_slot(std::span<const std::array<u8, 12>> slots, Vec3 direction) noexcept {
    for (u32 i = 0; i < slots.size(); ++i) {
        f32 d[3];
        std::memcpy(d, slots[i].data(), sizeof d);
        if (d[0] == direction.x && d[1] == direction.y && d[2] == direction.z) return i;
    }
    return 7;
}

u32 nth_directional(std::span<const BakeLight> lights, u32 ordinal) noexcept {
    if (ordinal > 6) return kNoIndex;
    for (u32 i = 0; i < lights.size(); ++i) {
        if (lights[i].kind != LightKind::Directional) continue;
        if (ordinal-- == 0) return i;
    }
    return kNoIndex;
}

bool baked_spot(const BakeLight& l) noexcept {
    return l.kind == LightKind::Spot && (l.usage & kLightUsageRuntime) == 0;
}

f32 spot_support_cos(const BakeLight& l) noexcept { return baked_spot(l) ? 0.f : l.cone_cos_outer; }

f32 baked_spot_scale(const BakeLight& l) noexcept { return kBakedSpotGain * (kBakedSpotExponent + 1.f) * runtime_cone_flux(l); }

f32 baked_spot_exponent() noexcept { return kBakedSpotExponent; }

f32 punctual_factor(const BakeLight& l, Vec3 surface) noexcept {
    if (l.kind == LightKind::Directional) return 1.f;
    const Vec3 to_light{l.position.x - surface.x, l.position.y - surface.y, l.position.z - surface.z};
    const f32 d = std::sqrt(to_light.x * to_light.x + to_light.y * to_light.y + to_light.z * to_light.z);
    const f32 inverse_power = 1.f / std::pow(d, l.atten_exponent);

    if (l.kind == LightKind::Point) {
        if (!(d <= l.range)) return 0.f;
        const f32 window = saturate_ratio(d / l.range - l.offset_start, l.offset_dist);
        const f32 attenuation = l.atten_exponent == 0.f ? saturate(1.f - d / l.fade_range)
                                                        : distance_term(inverse_power, fade_offset(l));
        return window * attenuation;
    }

    // Spot: range and the window run along the axis; the cone and falloff use the true direction.
    const f32 axial = -(to_light.x * l.direction.x + to_light.y * l.direction.y + to_light.z * l.direction.z);
    if (!(axial <= l.range)) return 0.f;
    const f32 window = saturate_ratio(axial - l.offset_start, l.offset_dist);
    const f32 attenuation = distance_term(inverse_power, fade_offset(l));
    const f32 cos_axis = d > 0.f ? saturate(axial / d) : 0.f;
    f32 cone = 0.f;
    if (baked_spot(l)) {
        // Its hemisphere is cut radially at range, as a point light's is: past fade_range the distance term turns negative.
        cone = axial > 0.f && d <= l.range ? baked_spot_scale(l) * std::pow(cos_axis, kBakedSpotExponent) : 0.f;
    } else {
        const f32 s = saturate_ratio(cos_axis - l.cone_cos_outer, l.cone_cos_inner - l.cone_cos_outer);
        cone = s * s * s * (s * (6.f * s - 15.f) + 10.f);
    }
    const f32 falloff = cos_axis > 0.f ? saturate(std::pow(cos_axis, l.spot_falloff)) : 0.f;
    return window * attenuation * cone * falloff;
}

f32 near_window_distance(const BakeLight& l, Vec3 from_light) noexcept {
    if (l.kind == LightKind::Point) return l.offset_start * l.range;
    if (l.kind != LightKind::Spot) return 0.f;
    const f32 cos_axis = from_light.x * l.direction.x + from_light.y * l.direction.y + from_light.z * l.direction.z;
    return cos_axis > 0.f ? l.offset_start / cos_axis : 0.f;
}

}  // namespace echo::bakes
