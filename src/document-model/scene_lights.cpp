// BAKE_LIGHTS_AUTHORING §4.2-§4.3: typed access to a light's SGLightParams row, the use modes and the legality
// rules. Offsets are codecs::SceneLight's; light_use_tests asserts them against that struct.
#include <echo/document-model/scene_lights.hpp>

#include <echo/foundation/keys.hpp>
#include <echo/spec-registry/light_prototypes.hpp>

#include <cmath>
#include <string>
#include <vector>

namespace echo::model {
namespace detail {
// bake6_tests' --bake6-mutant dir-refuse: Baked only on a directional is refused again instead of healed to Both.
bool g_dir_baked_refuses = false;
}  // namespace detail

namespace {

constexpr std::size_t kFlags = 0x00, kKind = 0x04, kPosition = 0x10, kColour = 0x1C, kIntensity = 0x28, kRange = 0x2C,
                      kFadeRange = 0x30, kOrientation = 0x34, kCone = 0x44, kDirection = 0x54, kConeCosInner = 0x60,
                      kConeCosOuter = 0x64, kFalloff = 0x68, kAtten = 0x6C, kOffsetStart = 0xA8, kLightMask = 0xD4,
                      kUsage = 0xDC;
// Stock rows repeat two fields: far_plane == range on 769 of 771 rows, and both words at +0x110 == cos(cone / 2) on
// all 200 spots (light_ops_tests re-derives both). An added light written without them keeps its prototype's.
constexpr std::size_t kFarPlane = 0x4C, kConeCosOuterRepeat = 0x110;

// The stock corpus's own tolerances (scene_light_tests' census): every row meets them.
constexpr f32 kCosTolerance = 1e-3f;
constexpr f32 kDirectionTolerance = 2e-3f;
// Six stock points have range and fade exactly 0.05 m, so 0.05 is the smallest legal range (design §4.2 said > 0.05).
constexpr f32 kMinRange = 0.05f;
constexpr f32 kMaxConeDeg = 179.f;
constexpr f32 kPi = 3.14159265358979f;
// R2-4's census (light_use_tests prints it): flag 0x100 is set on all 771 stock rows, so it is an invariant.
constexpr bool kActiveBitEveryRow = true;

using Row = std::array<u8, kSceneLightRowBytes>;

template <class T>
T get(const Row& row, std::size_t at) noexcept {
    T v{};
    std::memcpy(&v, row.data() + at, sizeof v);
    return v;
}
template <class T>
void put(Row& row, std::size_t at, T v) noexcept {
    std::memcpy(row.data() + at, &v, sizeof v);
}
Vec3 get_vec3(const Row& row, std::size_t at) noexcept { return {get<f32>(row, at), get<f32>(row, at + 4), get<f32>(row, at + 8)}; }

f32 to_rad(f32 deg) noexcept { return deg * (kPi / 180.f); }
f32 to_deg(f32 rad) noexcept { return rad * (180.f / kPi); }

Vec3 rotate_z(const Vec4& q) noexcept {
    return {2.f * (q.x * q.z + q.w * q.y), 2.f * (q.y * q.z - q.w * q.x), 1.f - 2.f * (q.x * q.x + q.y * q.y)};
}

registry::LightPrototypeKind prototype_kind(LightKind kind, bool live_shadow, bool sun) noexcept {
    switch (kind) {
        case LightKind::Spot: return live_shadow ? registry::LightPrototypeKind::spot_shadow : registry::LightPrototypeKind::spot;
        case LightKind::Directional: return sun ? registry::LightPrototypeKind::sun : registry::LightPrototypeKind::directional;
        case LightKind::Point: break;
    }
    return registry::LightPrototypeKind::point;
}

Diagnostic refusal(std::string code, std::string message, std::string subject = {}) {
    return {Severity::Blocking, std::move(code), std::move(message), std::move(subject), {}};
}

bool finite(f32 v) noexcept { return std::isfinite(v); }

// The invariants one row must hold on its own (§4.2, R2-4), named by field.
void row_findings(const SceneLight& light, const std::string& who, std::vector<Diagnostic>& out) {
    const Row& row = light.row;
    const auto bad = [&](const char* field, std::string why) {
        out.push_back(refusal("LIGHT.FIELD", who + ": " + field + " " + why, who));
    };
    const u32 kind = get<u32>(row, kKind);
    if (kind > static_cast<u32>(LightKind::Directional)) {
        bad("kind", "is " + std::to_string(kind) + "; a light is a point (0), spot (1) or directional (2)");
        return;
    }
    for (std::size_t at = kPosition; at < kAtten + 4; at += 4) {
        if (at == 0x48 || at == 0x4C || at == 0x50) continue;   // near, far, filter size: undecoded
        if (!finite(get<f32>(row, at))) {
            bad("value", "at row byte " + std::to_string(at) + " is not a number");
            return;
        }
    }
    if (!finite(get<f32>(row, kOffsetStart))) {
        bad("offset start", "is not a number");
        return;
    }
    const Vec3 colour = get_vec3(row, kColour);
    if (colour.x < 0.f || colour.y < 0.f || colour.z < 0.f) bad("colour", "has a negative channel");
    if (get<f32>(row, kIntensity) < 0.f) bad("intensity", "is negative");
    if (!(get<f32>(row, kRange) >= kMinRange)) bad("range", "must be at least 0.05 m");
    if (!(get<f32>(row, kFadeRange) > 0.f)) bad("fade range", "must be more than 0");
    const f32 atten = get<f32>(row, kAtten);
    if (atten != 1.f && atten != 2.f && atten != 3.f) bad("attenuation", "must be 1, 2 or 3");
    if (get<f32>(row, kOffsetStart) < 0.f) bad("offset start", "is negative");

    const f32 cos_inner = get<f32>(row, kConeCosInner);
    const f32 cos_outer = get<f32>(row, kConeCosOuter);
    if (kind == static_cast<u32>(LightKind::Spot)) {
        const f32 cone = get<f32>(row, kCone);
        if (!(cone > 0.f) || cone >= to_rad(kMaxConeDeg)) bad("cone", "must be more than 0 and less than 179 degrees");
        else if (std::fabs(cos_outer - std::cos(0.5f * cone)) > kCosTolerance) bad("cone", "and its outer cosine disagree");
        if (cos_inner < cos_outer) bad("inner cone", "is wider than the outer cone");
    } else if (cos_inner != -1.f || cos_outer != -1.f) {
        bad("penumbra", "of a point or directional light must be (-1, -1)");
    }

    const Vec4 q{get<f32>(row, kOrientation), get<f32>(row, kOrientation + 4), get<f32>(row, kOrientation + 8),
                 get<f32>(row, kOrientation + 12)};
    const Vec3 axis = rotate_z(q);
    const Vec3 dir = get_vec3(row, kDirection);
    if (std::fabs(axis.x - dir.x) > kDirectionTolerance || std::fabs(axis.y - dir.y) > kDirectionTolerance ||
        std::fabs(axis.z - dir.z) > kDirectionTolerance)
        bad("direction", "is not the orientation applied to +Z");

    const u32 flags = get<u32>(row, kFlags);
    if constexpr (kActiveBitEveryRow) {
        if ((flags & kLightFlagActive) == 0) bad("flags", "must keep 0x100 set");
    }
    if ((flags & kLightFlagSun) != 0 && kind != static_cast<u32>(LightKind::Directional))
        bad("sun", "is set on a light that is not directional");

    const u32 usage = get<u32>(row, kUsage);
    if ((usage & kLightUsageRuntime) == 0 && !light.baked)
        out.push_back(refusal("LIGHT.INERT",
                              who + " is neither baked nor added at runtime (usage bit 0 clear, not baked); it lights "
                                    "nothing. Choose Both, Live only or Finished only.",
                              who));
    if ((usage & kLightUsageRuntime) == 0 && kind == static_cast<u32>(LightKind::Directional))
        out.push_back(refusal("LIGHT.DIR_BAKED", who + " is a directional light marked Finished only; the bake has no baked "
                                                     "directional. Use Both or Live only.",
                              who));
}

std::string describe(const SceneLight& light, std::size_t index) {
    return "light " + std::to_string(index) + (light.name.empty() ? std::string() : " '" + light.name + "'");
}

// The fields `next` sets on a copy of `row`, each written only when it differs from `cur` (or always, after a kind
// re-seed), so an unchanged field keeps its stock bytes exactly.
void apply_fields(Row& row, const LightFields& cur, const LightFields& next, bool all, Status& notices) {
    if (all || !(next.colour_linear == cur.colour_linear)) {
        put(row, kColour, next.colour_linear.r);
        put(row, kColour + 4, next.colour_linear.g);
        put(row, kColour + 8, next.colour_linear.b);
    }
    if (all || next.intensity != cur.intensity) put(row, kIntensity, next.intensity);
    if (all || next.range != cur.range) {
        put(row, kRange, next.range);
        put(row, kFarPlane, next.range);
    }
    if (all || next.fade_range != cur.fade_range) put(row, kFadeRange, next.fade_range);
    if (next.kind == LightKind::Spot) {
        f32 inner = next.cone_inner_deg;
        if (inner > next.cone_outer_deg) {
            inner = next.cone_outer_deg;
            notices.add({Severity::Info, "LIGHT.CONE_CLAMPED", "The inner cone was wider than the outer cone, so it was "
                                                               "set to the outer cone.", {}, {}});
        }
        const bool outer_changed = all || next.cone_outer_deg != cur.cone_outer_deg;
        if (outer_changed) {
            const f32 cone = to_rad(next.cone_outer_deg);
            put(row, kCone, cone);
            const f32 cos_outer = std::cos(0.5f * cone);
            put(row, kConeCosOuter, cos_outer);
            put(row, kConeCosOuterRepeat, cos_outer);
            put(row, kConeCosOuterRepeat + 4, cos_outer);
        }
        if (all || inner != next.cone_inner_deg || next.cone_inner_deg != cur.cone_inner_deg)
            put(row, kConeCosInner, std::cos(0.5f * to_rad(inner)));
        if (all || next.spot_falloff != cur.spot_falloff) put(row, kFalloff, next.spot_falloff);
    } else {
        put(row, kConeCosInner, -1.f);
        put(row, kConeCosOuter, -1.f);
    }
    if (all || next.atten_exponent != cur.atten_exponent) put(row, kAtten, static_cast<f32>(next.atten_exponent));
    if (all || next.offset_start != cur.offset_start) put(row, kOffsetStart, next.offset_start);
    u32 flags = get<u32>(row, kFlags);
    const auto set_bit = [&](u32 bit, bool on) { flags = on ? (flags | bit) : (flags & ~bit); };
    if (all || next.baked_shadow != cur.baked_shadow) set_bit(kLightFlagBakedShadow, next.baked_shadow);
    if (all || next.live_shadow != cur.live_shadow) set_bit(kLightFlagLiveShadow, next.live_shadow);
    if (all || next.sun != cur.sun) set_bit(kLightFlagSun, next.sun);
    if (all || next.volumetric_fog != cur.volumetric_fog) set_bit(kLightFlagFog, next.volumetric_fog);
    if (all || next.light_shaft != cur.light_shaft) set_bit(kLightFlagShaft, next.light_shaft);
    put(row, kFlags, flags);
    if (all || next.light_mask != cur.light_mask) put(row, kLightMask, next.light_mask);
}

// The checks on the requested values themselves, so the refusal names the field the caller set.
Status check_requested(const LightFields& f) {
    Status status;
    const auto bad = [&](const char* field, const char* why) {
        status.add(refusal("LIGHT.FIELD", std::string(field) + " " + why, field));
    };
    for (f32 v : {f.colour_linear.r, f.colour_linear.g, f.colour_linear.b, f.intensity, f.range, f.fade_range,
                  f.cone_outer_deg, f.cone_inner_deg, f.spot_falloff, f.offset_start}) {
        if (!finite(v)) {
            bad("value", "is not a number");
            return status;
        }
    }
    if (static_cast<u32>(f.kind) > static_cast<u32>(LightKind::Directional)) bad("kind", "is not point, spot or directional");
    if (f.colour_linear.r < 0.f || f.colour_linear.g < 0.f || f.colour_linear.b < 0.f) bad("colour", "has a negative channel");
    if (f.intensity < 0.f) bad("intensity", "is negative");
    if (!(f.range >= kMinRange)) bad("range", "must be at least 0.05 m");
    if (!(f.fade_range > 0.f)) bad("fade range", "must be more than 0");
    if (f.atten_exponent < 1 || f.atten_exponent > 3) bad("attenuation", "must be 1, 2 or 3");
    if (f.offset_start < 0.f) bad("offset start", "is negative");
    if (f.sun && f.kind != LightKind::Directional) bad("sun", "is only for a directional light");
    if (f.kind == LightKind::Spot) {
        if (!(f.cone_outer_deg > 0.f) || f.cone_outer_deg >= kMaxConeDeg) bad("cone", "must be more than 0 and less than 179 degrees");
        if (f.cone_inner_deg < 0.f) bad("inner cone", "is negative");
    }
    return status;
}

Diagnostic dir_baked_healed() {
    return {Severity::Info, "LIGHT.DIR_BAKED",
            "A directional light cannot be Finished only (the bake has no baked directional), so it uses Both.", "use", {}};
}

}  // namespace

LightFields read_fields(const SceneLight& light) {
    const Row& row = light.row;
    LightFields f;
    const u32 kind = get<u32>(row, kKind);
    f.kind = kind <= static_cast<u32>(LightKind::Directional) ? static_cast<LightKind>(kind) : LightKind::Point;
    f.colour_linear = {get<f32>(row, kColour), get<f32>(row, kColour + 4), get<f32>(row, kColour + 8)};
    f.intensity = get<f32>(row, kIntensity);
    f.range = get<f32>(row, kRange);
    f.fade_range = get<f32>(row, kFadeRange);
    f.cone_outer_deg = to_deg(get<f32>(row, kCone));
    f.cone_inner_deg = to_deg(2.f * std::acos(std::fmax(-1.f, std::fmin(1.f, get<f32>(row, kConeCosInner)))));
    f.spot_falloff = get<f32>(row, kFalloff);
    const f32 atten = get<f32>(row, kAtten);
    f.atten_exponent = atten >= 0.f && atten < 16.f ? static_cast<u32>(atten) : 0u;
    f.offset_start = get<f32>(row, kOffsetStart);
    const u32 flags = get<u32>(row, kFlags);
    f.baked_shadow = (flags & kLightFlagBakedShadow) != 0;
    f.live_shadow = (flags & kLightFlagLiveShadow) != 0;
    f.sun = (flags & kLightFlagSun) != 0;
    f.volumetric_fog = (flags & kLightFlagFog) != 0;
    f.light_shaft = (flags & kLightFlagShaft) != 0;
    f.light_mask = get<u32>(row, kLightMask);
    return f;
}

Status write_fields(SceneLight& light, const LightFields& next) {
    Status status = check_requested(next);
    if (!status.ok()) return status;
    const LightFields cur = read_fields(light);
    if (next.kind != LightKind::Spot && next.kind == cur.kind &&
        (next.cone_outer_deg != cur.cone_outer_deg || next.cone_inner_deg != cur.cone_inner_deg ||
         next.spot_falloff != cur.spot_falloff)) {
        status.add(refusal("LIGHT.FIELD", "cone and falloff are spot settings; this light is not a spot", "cone"));
        return status;
    }

    SceneLight out = light;
    const bool reseed = next.kind != cur.kind;
    if (reseed) {
        LightUse use = use_of(light);
        if (use == LightUse::BakedOnly && next.kind == LightKind::Directional) {
            if (detail::g_dir_baked_refuses) {
                status.add(refusal("LIGHT.DIR_BAKED", "a Finished only light cannot become directional; the bake has no baked "
                                                      "directional. Switch it to Both or Live only first.", "kind"));
                return status;
            }
            use = LightUse::Both;
            status.add(dir_baked_healed());
        }
        // The undecoded bytes come from the new kind's prototype; colour, intensity, range, pose and id stay.
        out.row = registry::light_prototype(prototype_kind(next.kind, next.live_shadow, next.sun)).bytes;
        for (std::size_t at : {kPosition, kColour, kOrientation, kDirection})
            std::memcpy(out.row.data() + at, light.row.data() + at, at == kOrientation ? 16 : 12);
        std::memcpy(out.row.data() + kIntensity, light.row.data() + kIntensity, 8);   // intensity, range
        std::memcpy(out.row.data() + kLightEngineIdOffset, light.row.data() + kLightEngineIdOffset, 8);
        if (const Status kept = set_use(out, use); !kept.ok()) return kept;
    }
    apply_fields(out.row, cur, next, reseed, status);

    std::vector<Diagnostic> findings;
    row_findings(out, "this light", findings);
    for (Diagnostic& d : findings) status.add(std::move(d));
    if (!status.ok()) return status;
    light.row = out.row;
    light.baked = out.baked;
    return status;
}

LightUse use_of(const SceneLight& light) noexcept {
    if ((get<u32>(light.row, kUsage) & kLightUsageRuntime) == 0) return LightUse::BakedOnly;
    return light.baked ? LightUse::Both : LightUse::RuntimeOnly;
}

Status set_use(SceneLight& light, LightUse use) {
    Status status;
    const u32 kind = get<u32>(light.row, kKind);
    if (use == LightUse::BakedOnly && kind == static_cast<u32>(LightKind::Directional)) {
        if (detail::g_dir_baked_refuses) {
            status.add(refusal("LIGHT.DIR_BAKED", "a directional light cannot be Finished only; the bake has no baked "
                                                  "directional. Use Both or Live only.", "use"));
            return status;
        }
        use = LightUse::Both;
        status.add(dir_baked_healed());
    }
    if (kind > static_cast<u32>(LightKind::Directional)) {
        status.add(refusal("LIGHT.FIELD", "this light's kind is not point, spot or directional", "kind"));
        return status;
    }
    const UseEncoding& enc = use_encoding(use);
    u32 flags = get<u32>(light.row, kFlags);
    if (enc.prototype_runtime_bits) {
        const registry::LightPrototype& proto = registry::light_prototype(
            prototype_kind(static_cast<LightKind>(kind), (flags & kLightFlagLiveShadow) != 0, (flags & kLightFlagSun) != 0));
        flags = (flags & ~kLightRuntimeBits) | (get<u32>(proto.bytes, kFlags) & kLightRuntimeBits);
    }
    flags = (flags & ~enc.clear_flags) | enc.set_flags;
    put(light.row, kFlags, flags);
    put(light.row, kUsage, enc.usage);
    light.baked = enc.baked;
    return status;
}

bool starts_off(const SceneLight& light) noexcept { return (get<u32>(light.row, kFlags) & kLightFlagActive) == 0; }

Status check_lights(std::span<const SceneLight> lights) {
    std::vector<Diagnostic> findings;
    std::size_t directionals = 0;
    std::size_t suns = 0;
    for (std::size_t i = 0; i < lights.size(); ++i) {
        row_findings(lights[i], describe(lights[i], i), findings);
        if (get<u32>(lights[i].row, kKind) == static_cast<u32>(LightKind::Directional)) {
            ++directionals;
            if ((get<u32>(lights[i].row, kFlags) & kLightFlagSun) != 0) ++suns;
        }
    }
    if (directionals > kMaxDirectionalLights)
        findings.push_back(refusal("LIGHT.DIR_SLOTS",
                                   std::to_string(directionals) + " directional lights; the engine has " +
                                       std::to_string(kMaxDirectionalLights) + " slots. Remove one or make it a spot.",
                                   std::to_string(directionals)));
    if (suns > 1)
        findings.push_back(refusal("LIGHT.SUN_COUNT",
                                   std::to_string(suns) + " lights are marked as the sun; a level has one. Clear the "
                                                          "sun setting on the others.",
                                   std::to_string(suns)));
    return Status(std::move(findings));
}

u64 mint_light_engine_id(std::string_view map_name, std::string_view light_name) {
    Result<keys::MapScopedKey> key = keys::map_scoped(map_name, light_name);
    return key.has_value() ? static_cast<u64>(key.value().hash) : 0;
}

}  // namespace echo::model
