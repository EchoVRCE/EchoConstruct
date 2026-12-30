#include <echo/renderer/runtime_lights.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <immintrin.h>
#include <atomic>
#include <memory>
#include <mutex>

namespace echo::render {
namespace {

using bakes::BakeLight;
using bakes::LightKind;
using bakes::LightRoute;
using bakes::Rgb;

f32 half_round(f32 v) { return _mm_cvtss_f32(_mm_cvtph_ps(_mm_cvtps_ph(_mm_set_ss(v), _MM_FROUND_TO_NEAREST_INT))); }

// A light's placement and reach: a colour or brightness edit keeps the key.
u64 placement_key(const bakes::BakeLight& l) noexcept {
    u64 h = 0xCBF29CE484222325ull;
    const auto mix = [&h](u32 v) {
        h ^= v;
        h *= 0x100000001B3ull;
    };
    mix(static_cast<u32>(l.kind));
    for (const f32 f : {l.position.x, l.position.y, l.position.z, l.direction.x, l.direction.y, l.direction.z, l.range,
                        l.cone_cos_outer, l.cone_cos_inner}) {
        mix(std::bit_cast<u32>(f));
    }
    return h;
}

// The flag bits LightUse::BakedOnly clears and Both takes from the kind prototype (document-model
// kLightRuntimeBits): diffuse, specular, volume and fog.
constexpr u32 kRuntimeUseBits = 0x1 | 0x2 | 0x20 | 0x800;

bool previewed(const BakeLight& l, const BakedOnlyPreview& preview) {
    return preview.on && (l.usage & bakes::kLightUsageRuntime) == 0
        && !std::binary_search(preview.baked.begin(), preview.baked.end(), placement_key(l));
}

std::mutex& preview_mutex() {
    static std::mutex m;
    return m;
}
std::shared_ptr<const BakedOnlyPreview>& process_preview() {
    static std::shared_ptr<const BakedOnlyPreview> preview = std::make_shared<const BakedOnlyPreview>();
    return preview;
}
std::atomic<u32> g_previewed_baked_only{0};

// The runtime adds a light only when its usage bit 0 is set (E5). A Runtime only light (baked false) is Ignored by
// the bake and drawn as a Both light is; a baked one is drawn unless its rule bakes it whole.
bool drawn_at_runtime(const BakeLight& l) {
    if ((l.usage & bakes::kLightUsageRuntime) == 0) return false;
    if (!l.baked) return true;
    return l.rule.route == LightRoute::RuntimeDirOcc || l.rule.route == LightRoute::RuntimePunOcc
        || l.rule.route == LightRoute::RuntimeOnly;
}

// SGLightParams -> SGForwardLight flags, bit for bit as the engine packs them (the flags word at
// out+12): `(light_mask << 16) | bits`. 0x20 and 0x100 are carried though no preview shader reads them.
u32 forward_flags(const BakeLight& l, bool shade_specular) {
    u32 f = l.light_mask << 16;
    if (l.flags & 0x1) f |= kRtDiffuse;
    if ((l.flags & 0x2) && shade_specular) f |= kRtSpecular;
    if (l.flags & 0x800) f |= kRtFog;
    if (l.flags & 0x40) f |= kRtLightsStatic;
    if (l.flags & 0x20) f |= kRtLightsVolume;
    if (l.flags & 0x80) f |= 0x20;
    if (l.flags & bakes::kPunOccLightFlag) f |= kRtPunctualOcc;
    if (l.flags & 0x4) f |= kRtDirOcc;
    if (l.flags & 0x10000000) f |= 0x100;
    return f;
}

RuntimeLightGpu pack(const BakeLight& l, bool shade_specular) {
    RuntimeLightGpu g{};
    g.flags = forward_flags(l, shade_specular);
    g.kind = static_cast<u32>(l.kind);
    if (l.kind == LightKind::Directional) {
        g.pos[0] = half_round(-l.direction.x);
        g.pos[1] = half_round(-l.direction.y);
        g.pos[2] = half_round(-l.direction.z);
    } else {
        g.pos[0] = l.position.x;
        g.pos[1] = l.position.y;
        g.pos[2] = l.position.z;
    }
    g.dir[0] = half_round(-l.direction.x);
    g.dir[1] = half_round(-l.direction.y);
    g.dir[2] = half_round(-l.direction.z);
    g.range = half_round(l.range);
    g.colour[0] = half_round(l.colour.r * l.intensity);
    g.colour[1] = half_round(l.colour.g * l.intensity);
    g.colour[2] = half_round(l.colour.b * l.intensity);
    g.atten_n = half_round(l.atten_exponent);
    g.fade_offset = half_round(l.atten_exponent == 0.f ? l.fade_range : 1.f / std::pow(l.fade_range, l.atten_exponent));
    g.offset_start = half_round(l.offset_start);
    g.offset_dist = half_round(l.offset_dist);
    g.cos_outer = half_round(l.cone_cos_outer);
    g.cos_inner = half_round(l.cone_cos_inner);
    g.falloff = half_round(l.spot_falloff);
    return g;
}

struct V3 {
    f32 x, y, z;
};
V3 v3(Vec3 v) { return {v.x, v.y, v.z}; }
V3 v3(const f32* v) { return {v[0], v[1], v[2]}; }
V3 operator+(V3 a, V3 b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
V3 operator-(V3 a, V3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
V3 operator*(V3 a, f32 s) { return {a.x * s, a.y * s, a.z * s}; }
V3 operator*(V3 a, V3 b) { return {a.x * b.x, a.y * b.y, a.z * b.z}; }
f32 dot(V3 a, V3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
f32 length(V3 a) { return std::sqrt(dot(a, a)); }
V3 normalize(V3 a) { return a * (1.f / length(a)); }
V3 rgb(Rgb c) { return {c.r, c.g, c.b}; }
// HLSL saturate: NaN goes to 0.
f32 saturate(f32 x) { return x > 0.f ? (x < 1.f ? x : 1.f) : 0.f; }
f32 saturate_ratio(f32 x, f32 d) { return d == 0.f ? (x > 0.f ? 1.f : 0.f) : saturate(x / d); }

V3 brdf(const RuntimeSurface& s, V3 l, u32 flags) {
    const V3 n = v3(s.n), v = v3(s.v), f0 = rgb(s.f0);
    const f32 ndl = saturate(dot(n, l));
    V3 c = (flags & kRtDiffuse) ? rgb(s.diff_colour) * (0.31830987f * ndl) : V3{0, 0, 0};
    if ((flags & kRtSpecular) && ndl > 0.f) {
        const V3 h = normalize(v + l);
        const f32 ndh = saturate(dot(n, h));
        const f32 ndv = saturate(dot(n, v));
        const f32 a2 = s.alpha * s.alpha;
        f32 k = 0.5f * s.alpha + 0.5f;
        k *= k;
        const f32 g1l = 1.f / (ndl + std::sqrt(ndl * ndl * (1.f - k) + k));
        const f32 g1v = 1.f / (ndv + std::sqrt(ndv * ndv * (1.f - k) + k));
        const f32 t = ndh * ndh * (a2 - 1.f) + 1.f;
        const f32 d = a2 / (3.1415927f * t * t);
        const f32 schlick = std::pow(1.f - saturate(dot(l, h)), 5.f);
        const V3 f = f0 + (V3{1, 1, 1} - f0) * schlick;
        c = c + f * (d * g1l * g1v * ndl * saturate(dot(f0, V3{333.f, 333.f, 333.f})));
    }
    return c;
}

bool masked_out(const RuntimeLightGpu& l, u32 gate, u32 lpidx) { return (l.flags & gate) == 0 || ((l.flags >> 16) & (lpidx >> 16)) == 0; }

V3 directional(const RuntimeLightGpu& l, const RuntimeSurface& s, u32 gate, u32 lpidx, f32 shadow, V3 eye, f32 fog_density) {
    if (masked_out(l, gate, lpidx)) return {0, 0, 0};
    const f32 fog = (l.flags & kRtFog) ? std::exp(-fog_density * length(eye - v3(s.p))) : 1.f;
    return v3(l.colour) * (shadow * fog) * brdf(s, v3(l.pos), l.flags);
}

V3 punctual(const RuntimeLightGpu& l, const RuntimeSurface& s, u32 gate, u32 lpidx, f32 pun_occ, V3 eye, f32 fog_density) {
    if (masked_out(l, gate, lpidx)) return {0, 0, 0};
    const V3 to_light = v3(l.pos) - v3(s.p);
    const f32 d = length(to_light);
    const V3 dir_to_light = to_light * (1.f / d);
    const f32 occ = (l.flags & kRtPunctualOcc) ? pun_occ : 1.f;
    if (l.kind == static_cast<u32>(LightKind::Point)) {
        if (d > l.range) return {0, 0, 0};
        const f32 window = saturate_ratio(d / l.range - l.offset_start, l.offset_dist);
        f32 atten = l.atten_n == 0.f ? saturate(1.f - d / l.fade_offset) : 1.f / std::exp2(std::log2(d) * l.atten_n) - l.fade_offset;
        atten = std::fmin(atten, 1.0e4f);
        V3 radiance = v3(l.colour) * (window * atten * occ);
        if (l.flags & kRtFog) radiance = radiance * (std::exp(-fog_density * d) * std::exp(-fog_density * length(eye - v3(s.p))));
        return radiance * brdf(s, dir_to_light, l.flags);
    }
    const f32 axial = dot(to_light, v3(l.dir));
    const f32 in_range = axial <= l.range ? 1.f : 0.f;
    const f32 window = saturate_ratio(axial - l.offset_start, l.offset_dist);
    const f32 atten = std::fmin(1.f / std::exp2(std::log2(d) * l.atten_n) - l.fade_offset, 1.0e4f);
    const f32 t = saturate(dot(v3(l.dir), dir_to_light));
    const f32 cs = saturate_ratio(t - l.cos_outer, l.cos_inner - l.cos_outer);
    const f32 cone = cs * cs * cs * (cs * (6.f * cs - 15.f) + 10.f);
    const f32 falloff = saturate(std::pow(t, l.falloff));
    const f32 factor = in_range * window * atten * cone * falloff;
    if (!(factor > 1.0e-4f)) return {0, 0, 0};
    return v3(l.colour) * (occ * factor) * brdf(s, dir_to_light, l.flags);
}

}  // namespace

static RuntimeLightSet pack_game_lights(std::span<const BakeLight> lights, bool shade_specular);

std::vector<u64> baked_only_light_keys(std::span<const BakeLight> lights) {
    std::vector<u64> keys;
    for (const BakeLight& l : lights)
        if ((l.usage & bakes::kLightUsageRuntime) == 0) keys.push_back(placement_key(l));
    std::sort(keys.begin(), keys.end());
    keys.erase(std::unique(keys.begin(), keys.end()), keys.end());
    return keys;
}

RuntimeLightSet pack_runtime_lights(std::span<const BakeLight> lights, bool shade_specular, const BakedOnlyPreview& preview) {
    if (!preview.on) return pack_game_lights(lights, shade_specular);
    std::vector<BakeLight> shown(lights.begin(), lights.end());
    for (BakeLight& l : shown) {
        if (!previewed(l, preview)) continue;
        l.usage |= bakes::kLightUsageRuntime;
        l.flags |= kRuntimeUseBits;
        l.baked = false;
    }
    return pack_game_lights(shown, shade_specular);
}

void set_baked_only_preview(BakedOnlyPreview preview) {
    std::sort(preview.baked.begin(), preview.baked.end());
    auto shared = std::make_shared<const BakedOnlyPreview>(std::move(preview));
    const std::lock_guard lock(preview_mutex());
    process_preview() = std::move(shared);
}

u32 previewed_baked_only_lights() { return g_previewed_baked_only.load(std::memory_order_relaxed); }

RuntimeLightSet pack_runtime_lights(std::span<const BakeLight> lights, bool shade_specular) {
    std::shared_ptr<const BakedOnlyPreview> preview;
    {
        const std::lock_guard lock(preview_mutex());
        preview = process_preview();
    }
    u32 drawn = 0;
    for (const BakeLight& l : lights) drawn += previewed(l, *preview) ? 1u : 0u;
    g_previewed_baked_only.store(drawn, std::memory_order_relaxed);
    return pack_runtime_lights(lights, shade_specular, *preview);
}

RuntimeLightSet pack_game_lights(std::span<const BakeLight> lights, bool shade_specular) {
    RuntimeLightSet set;
    const BakeLight* primary = nullptr;
    for (const BakeLight& l : lights) {
        if (l.kind != LightKind::Directional || !drawn_at_runtime(l)) continue;
        if (primary == nullptr || ((l.flags & bakes::kSunLightFlag) && !(primary->flags & bakes::kSunLightFlag))) primary = &l;
    }
    if (primary != nullptr) {
        set.lights.push_back(pack(*primary, shade_specular));
        set.primary_count = 1;
        set.cascade_shadowed = casts_cascades(*primary);
        set.primary_direction = primary->direction;
        set.primary_filter_size = primary->filter_size;
        set.primary_slot = primary->sun_gate_open ? kDirSlotAny : primary->dir_slot;
    }
    std::array<RuntimeLightGpu, kLevelDirSlots> table{};
    bool table_filled = false;
    for (const BakeLight& l : lights) {
        if (!drawn_at_runtime(l)) continue;
        if (l.kind == LightKind::Directional) {
            set.other_directional += &l == primary ? 0u : 1u;
            // As the engine picks them: a directional light with a diffuse or specular bit, unless it carries 0x80 without
            // 0x40 or 0x20, packs itself into its slot; slot -1 packs into slot 0, slots from 7 up are skipped.
            const bool packs = (l.flags & 0x3) != 0 && !((l.flags & 0x80) && !(l.flags & 0x40) && !(l.flags & 0x20));
            const u32 slot = l.dir_slot == kDirSlotAny ? 0u : l.dir_slot;
            if (packs && slot < kLevelDirSlots) {
                table[slot] = pack(l, shade_specular);
                table_filled = true;
            }
            continue;
        }
        set.lights.push_back(pack(l, shade_specular));
    }
    set.level_first = static_cast<u32>(set.lights.size());
    if (table_filled) {
        set.lights.insert(set.lights.end(), table.begin(), table.end());
        set.level_slots = kLevelDirSlots;
    }
    return set;
}

bool casts_cascades(const BakeLight& l) {
    if (l.kind != LightKind::Directional || (l.flags & 0x204) == 0) return false;
    const bool sun = (l.flags & bakes::kSunLightFlag) && !(l.flags & bakes::kPunOccLightFlag);
    return sun || ((l.flags & 0x4) && l.shadow_mask != 0);
}

bool primary_reaches(u32 lpidx, u32 primary_slot) {
    const u32 dl = (lpidx >> 8) & 0xFF;
    if (dl & 0x80) return false;
    return primary_slot == kDirSlotAny || (dl & (1u << (primary_slot & 31))) != 0;
}

f32 unshadowed_primary(const RuntimeLightGpu& primary, f32 dir_occ) { return (primary.flags & kRtDirOcc) ? dir_occ : 1.f; }

Rgb runtime_direct(const RuntimeLightSet& set, const RuntimeSurface& s, u32 gate, u32 lpidx, f32 primary_shadow, f32 dir_occ, f32 pun_occ,
                   Vec3 eye, f32 fog_density) {
    V3 sum{0, 0, 0};
    const u32 dl = (lpidx >> 8) & 0xFF;
    if (dl & 0x80) {
        const u32 slot = dl & 0x7F;
        if (slot < set.level_slots) {
            const RuntimeLightGpu& l = set.lights[set.level_first + slot];
            sum = sum + directional(l, s, gate, lpidx, unshadowed_primary(l, dir_occ), v3(eye), fog_density);
        }
    } else if (primary_reaches(lpidx, set.primary_slot)) {
        for (u32 i = 0; i < set.primary_count; ++i) sum = sum + directional(set.lights[i], s, gate, lpidx, primary_shadow, v3(eye), fog_density);
    }
    for (std::size_t j = set.primary_count; j < set.level_first; ++j) {
        sum = sum + punctual(set.lights[j], s, gate, lpidx, pun_occ, v3(eye), fog_density);
    }
    return {sum.x, sum.y, sum.z};
}

std::vector<u64> punocc_light_keys(std::span<const bakes::BakeLight> lights) {
    std::vector<u64> keys;
    for (const bakes::BakeLight& l : lights) {
        if (l.flags & bakes::kPunOccLightFlag) keys.push_back(placement_key(l));
    }
    std::sort(keys.begin(), keys.end());
    keys.erase(std::unique(keys.begin(), keys.end()), keys.end());
    return keys;
}

std::vector<bakes::BakeLight> unmask_uncovered_punocc(std::span<const bakes::BakeLight> lights, std::span<const u64> covered) {
    std::vector<bakes::BakeLight> out(lights.begin(), lights.end());
    for (bakes::BakeLight& l : out) {
        if ((l.flags & bakes::kPunOccLightFlag) && !std::binary_search(covered.begin(), covered.end(), placement_key(l))) {
            l.flags &= ~bakes::kPunOccLightFlag;
        }
    }
    return out;
}

}  // namespace echo::render
