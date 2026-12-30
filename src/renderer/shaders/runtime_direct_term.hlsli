// NOTICE: parts of this file are adapted from, or describe, Echo VR's shaders, solely for interoperability (an
// accurate material preview). They are not original EchoConstruct work and this file is excluded from
// EchoConstruct's MIT licence. All rights belong to their respective owners (Echo VR's developer and publisher); no
// ownership is claimed, EchoConstruct is not affiliated with or endorsed by them, and the adapted parts will be
// removed on a rights holder's request. See NOTICE and LICENSE.
// The game's runtime direct term (BAKE design 7, BK14): the primary directional light and the clustered
// point and spot lights, transcribed from the lightmapped static PS (ps_09.ll, RENDER_D3D12_FULL_0810) and
// the volume-lit PS 7014357709ad5097. our notes holds the line map. The includer samples the
// occlusion (DirOcc/PunOcc for lightmapped surfaces, dirshadow/lightshadow volumes for volume-lit ones)
// and passes it in, so the preview, the probe capture and runtime_direct_check.hlsl share one body.
// runtime_lights.cpp holds the CPU twin and the packer that fills RuntimeLight.
#ifndef RUNTIME_DIRECT_TERM_HLSLI
#define RUNTIME_DIRECT_TERM_HLSLI

// SGForwardLight flags as the shader tests them.
#define RT_DIFFUSE      0x1u
#define RT_SPECULAR     0x2u
#define RT_FOG          0x4u
#define RT_LIGHTS_STATIC 0x8u    // gate for lightmapped surfaces and moving (PREVPOSITION) volume-lit ones
#define RT_LIGHTS_VOLUME 0x10u   // gate for the LODFADE volume-lit family (7014357709ad5097)
#define RT_PUNCTUAL_OCC 0x40u    // x PunOcc (lightmapped) or lightshadow (volume-lit)
#define RT_DIR_OCC      0x80u    // x DirOcc (lightmapped) or dirshadow (volume-lit)

#define RT_DIR_SLOT_ANY 0xFFFFFFFFu   // k_primary_dir_light_idx -1: every surface's slot mask passes

#define RT_KIND_POINT 0u
#define RT_KIND_SPOT  1u
#define RT_KIND_DIRECTIONAL 2u

// 80 B; runtime_lights.hpp mirrors it. Every field is rounded through half as the engine packs it.
struct RuntimeLight {
    float3 pos;          // point/spot: world position; directional: the unit vector TO the light
    uint   flags;        // forward flags above
    float3 dir;          // spot: the way it points (-(SGLightParams +84))
    float  range;
    float3 colour;       // colour * intensity
    float  fade_offset;  // n == 0: fade_range; else fade_range^-n
    float  atten_n;
    float  offset_start;
    float  offset_dist;
    float  cos_outer;
    float  cos_inner;
    float  falloff;
    uint   kind;
    uint   pad;
};

// The surface as ps_09's BRDF reads it: diffColor = (albedo - metal * albedo) * diffInt, F0' the
// tinted Fresnel base, alpha = rough^2.
struct RuntimeSurface {
    float3 p;
    float3 n;
    float3 v;             // normalize(eye - p)
    float3 diff_colour;
    float3 f0;
    float  alpha;
};

// ps_09.ll:3427-3572 (point), 3940-4060 (spot), 4773-4913 (directional): one body for all three.
float3 rt_brdf(RuntimeSurface s, float3 l, uint flags) {
    const float ndl = saturate(dot(s.n, l));
    float3 c = (flags & RT_DIFFUSE) != 0u ? s.diff_colour * 0.31830987f * ndl : float3(0.0f, 0.0f, 0.0f);
    if ((flags & RT_SPECULAR) != 0u && ndl > 0.0f) {
        const float3 h = normalize(s.v + l);
        const float ndh = saturate(dot(s.n, h));
        const float ndv = saturate(dot(s.n, s.v));
        const float a2 = s.alpha * s.alpha;
        float k = 0.5f * s.alpha + 0.5f;
        k *= k;
        const float g1l = 1.0f / (ndl + sqrt(ndl * ndl * (1.0f - k) + k));
        const float g1v = 1.0f / (ndv + sqrt(ndv * ndv * (1.0f - k) + k));
        const float t = ndh * ndh * (a2 - 1.0f) + 1.0f;
        const float d = a2 / (3.1415927f * t * t);
        const float3 f = s.f0 + (1.0f - s.f0) * pow(1.0f - saturate(dot(l, h)), 5.0f);
        c += d * g1l * g1v * ndl * saturate(dot(s.f0, float3(333.0f, 333.0f, 333.0f))) * f;
    }
    return c;
}

// x / 0 then saturate, as the shader divides: 1 above zero, 0 otherwise.
float rt_saturate_ratio(float x, float d) {
    if (d == 0.0f) return x > 0.0f ? 1.0f : 0.0f;
    return saturate(x / d);
}

// The primary light's shadow when its cascades are off [ps_09.ll:4721-4723]: DirOcc (or dirshadow)
// where flag 0x80 asks for it. With the cascades on, the includer passes their result instead.
float rt_unshadowed_primary(RuntimeLight l, float dir_occ) { return (l.flags & RT_DIR_OCC) != 0u ? dir_occ : 1.0f; }

// `lpidx` is the surface's LPIDX (SGInstanceDataPacked +28): probe | dl << 8 | LightMaskBitFlags << 16.
// Every light is gated by its flag bit and by its light_mask (the flags' high half) meeting the
// surface's [ps_09.ll:1605, 3317, 3685, 4158].
bool rt_masked_out(RuntimeLight l, uint gate, uint lpidx) { return (l.flags & gate) == 0u || ((l.flags >> 16) & (lpidx >> 16)) == 0u; }

// Whether the surface takes k_primary_dir_light [ps_09.ll:4091-4161, 4726-4732]: dl < 0x80 and dl's bit
// for the light's slot. At dl >= 0x80 the shader takes the level's directional-light table entry
// dl & 127 instead (rt_direct).
bool rt_primary_reaches(uint lpidx, uint primary_slot) {
    const uint dl = (lpidx >> 8) & 0xFFu;
    if ((dl & 0x80u) != 0u) return false;
    return primary_slot == RT_DIR_SLOT_ANY || (dl & (1u << (primary_slot & 31u))) != 0u;
}

// Whether a full 32-bit reflectioncb.k_dirlight_mask (a dynamic's ~0) takes the primary: its slot's bit, or any slot.
bool rt_dirlight_mask_reaches(uint mask, uint primary_slot) {
    return primary_slot == RT_DIR_SLOT_ANY || (mask & (1u << (primary_slot & 31u))) != 0u;
}

// The primary directional light (ps_09.ll:4087-4917); `shadow` multiplies its radiance [:4733-4745].
// `fog_density` is k_fog_density.
float3 rt_directional(RuntimeLight l, RuntimeSurface s, uint gate, uint lpidx, float shadow, float3 eye, float fog_density) {
    if (rt_masked_out(l, gate, lpidx)) return float3(0.0f, 0.0f, 0.0f);
    const float fog = (l.flags & RT_FOG) != 0u ? exp(-fog_density * length(eye - s.p)) : 1.0f;
    return l.colour * shadow * fog * rt_brdf(s, l.pos, l.flags);
}

// The radiance one clustered point or spot light brings to p, before the BRDF (ps_09.ll:3334-3574 point,
// 3700-4077 spot). False where the shader skips the light: past a point's range, or a spot's factor at or
// under 1e-4. `occ` is the occlusion the includer passes.
bool rt_punctual_radiance(RuntimeLight l, float3 p, float occ, float3 eye, float fog_density, out float3 radiance,
                          out float3 dir_to_light) {
    radiance = float3(0.0f, 0.0f, 0.0f);
    const float3 to_light = l.pos - p;
    const float d = length(to_light);
    dir_to_light = to_light / d;
    if (l.kind == RT_KIND_POINT) {
        if (d > l.range) return false;
        const float window = rt_saturate_ratio(d / l.range - l.offset_start, l.offset_dist);
        float atten = l.atten_n == 0.0f ? saturate(1.0f - d / l.fade_offset)
                                        : 1.0f / exp2(log2(d) * l.atten_n) - l.fade_offset;
        atten = min(atten, 1.0e4f);
        radiance = l.colour * window * atten * occ;
        if ((l.flags & RT_FOG) != 0u) radiance *= exp(-fog_density * d) * exp(-fog_density * length(eye - p));
        return true;
    }
    const float axial = dot(to_light, l.dir);
    const float in_range = axial <= l.range ? 1.0f : 0.0f;
    const float window = rt_saturate_ratio(axial - l.offset_start, l.offset_dist);
    const float atten = min(1.0f / exp2(log2(d) * l.atten_n) - l.fade_offset, 1.0e4f);
    const float t = saturate(dot(l.dir, dir_to_light));
    const float cs = rt_saturate_ratio(t - l.cos_outer, l.cos_inner - l.cos_outer);
    const float cone = cs * cs * cs * (cs * (6.0f * cs - 15.0f) + 10.0f);
    const float falloff = saturate(pow(t, l.falloff));
    const float factor = in_range * window * atten * cone * falloff;
    if (!(factor > 1.0e-4f)) return false;
    radiance = occ * factor * l.colour;
    return true;
}

// One clustered point or spot light. `pun_occ` is PunOcc (or lightshadow); the spot's shadow-map lerp is
// not drawn.
float3 rt_punctual(RuntimeLight l, RuntimeSurface s, uint gate, uint lpidx, float pun_occ, float3 eye, float fog_density) {
    if (rt_masked_out(l, gate, lpidx)) return float3(0.0f, 0.0f, 0.0f);
    const float occ = (l.flags & RT_PUNCTUAL_OCC) != 0u ? pun_occ : 1.0f;
    float3 radiance, dir_to_light;
    if (!rt_punctual_radiance(l, s.p, occ, eye, fog_density, radiance, dir_to_light)) return radiance;
    return radiance * rt_brdf(s, dir_to_light, l.flags);
}

// `lights`: [0, primary_count) is the primary directional light, [primary_count, count) the punctual
// ones, [count, count + level_slots) the level's directional-light table (runtime_lights.hpp).
// `primary_slot` is k_primary_dir_light_idx. A table light takes no cascades: DirOcc where its flags ask.
float3 rt_direct(StructuredBuffer<RuntimeLight> lights, uint primary_count, uint count, uint level_slots, RuntimeSurface s,
                 uint gate, uint lpidx, uint primary_slot, float primary_shadow, float dir_occ, float pun_occ, float3 eye,
                 float fog_density, bool punctual = true) {
    float3 sum = float3(0.0f, 0.0f, 0.0f);
    const uint dl = (lpidx >> 8) & 0xFFu;
    if ((dl & 0x80u) != 0u) {
        const uint slot = dl & 0x7Fu;
        if (slot < level_slots) {
            const RuntimeLight l = lights[count + slot];
            sum += rt_directional(l, s, gate, lpidx, rt_unshadowed_primary(l, dir_occ), eye, fog_density);
        }
    } else if (rt_primary_reaches(lpidx, primary_slot)) {
        for (uint i = 0u; i < primary_count; ++i) sum += rt_directional(lights[i], s, gate, lpidx, primary_shadow, eye, fog_density);
    }
    if (!punctual) return sum;
    for (uint j = primary_count; j < count; ++j) sum += rt_punctual(lights[j], s, gate, lpidx, pun_occ, eye, fog_density);
    return sum;
}

#endif
