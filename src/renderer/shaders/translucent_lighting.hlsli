// NOTICE: parts of this file are adapted from, or describe, Echo VR's shaders, solely for interoperability (an
// accurate material preview). They are not original EchoConstruct work and this file is excluded from
// EchoConstruct's MIT licence. All rights belong to their respective owners (Echo VR's developer and publisher); no
// ownership is claimed, EchoConstruct is not affiliated with or endorsed by them, and the adapted parts will be
// removed on a rights holder's request. See NOTICE and LICENSE.
// The engine's forward lighting for lit translucents, transcribed once from dyson's shell PS be09bd0b9f57
// (shaderset 0x0C219725472F852B, ps_0C219725472F852B_e000_be09bd0b9f57.ll): the part after the surface's discard
// (:1492-2322). A surface function supplies the emissive colour, the alpha, the albedo and the normal; this adds
// the clustered point lights (:1537-1776), the clustered spot lights (:1792-2171) and one entry of the level's
// directional-light table (:2176-2308), all diffuse only, to the emissive.
//
// The decal loop (:637-1490) is not drawn: the preview has no decal buffer, and without decals it leaves the
// albedo, normal and emissive as the surface wrote them and the Fresnel base at 0. The clusters are only a
// cull, so every light is visited with the shader's own range tests; a spot's moment shadow map
// (:1951-2086) is not drawn, as in rt_punctual.
#ifndef TRANSLUCENT_LIGHTING_HLSLI
#define TRANSLUCENT_LIGHTING_HLSLI

#include "runtime_direct_term.hlsli"

struct TranslucentSurface {
    float3 p;
    float3 n;             // normalize(NORMALWS)
    float3 albedo;        // the surface's base texel rgb
    float  fresnel0;      // a decal writes it; 0 without one
};

// reflectioncb (cb5) as this template reads it: k_light_mask gates every light with flag 0x8, and
// k_dirlight_mask & ~0x80 picks the one level directional light.
struct TranslucentLightMasks {
    uint light_mask;
    uint dirlight_mask;
};

// :1704-1747, the same body for all three light kinds: diffuse x (1 - F) with F a Schlick term on L.H that
// sat(1000 x F0) switches off at F0 = 0. No specular lobe.
float3 tl_diffuse(TranslucentSurface s, float3 l, float3 v, uint flags) {
    const float ndl = dot(l, s.n);
    if (!(ndl > 0.0f) || (flags & RT_DIFFUSE) == 0u) return float3(0.0f, 0.0f, 0.0f);
    const float3 h = normalize(v + l);
    const float f = (pow(1.0f - saturate(dot(l, h)), 5.0f) * (1.0f - s.fresnel0) + s.fresnel0) * saturate(s.fresnel0 * 1000.0f);
    return s.albedo * 0.318309873f * (1.0f - f) * saturate(ndl);
}

// Neither loop multiplies PunOcc: the template has no lightmap, so flag 0x40 is not read.
float3 tl_punctual(RuntimeLight l, TranslucentSurface s, float3 v, TranslucentLightMasks m, float3 eye, float fog_density) {
    if (rt_masked_out(l, RT_LIGHTS_STATIC, m.light_mask << 16)) return float3(0.0f, 0.0f, 0.0f);
    float3 radiance, dir_to_light;
    if (!rt_punctual_radiance(l, s.p, 1.0f, eye, fog_density, radiance, dir_to_light)) return radiance;
    return radiance * tl_diffuse(s, dir_to_light, v, l.flags);
}

// `lights` is the preview's runtime light table (runtime_direct_term.hlsli rt_direct): [primary_count, count) the
// punctual lights, [count, count + level_slots) the level's directional-light table. The primary light is
// not read. A table index past the end reads zeros on the GPU, whose flags gate the light out.
float3 translucent_lighting(StructuredBuffer<RuntimeLight> lights, uint primary_count, uint count, uint level_slots,
                            TranslucentSurface s, TranslucentLightMasks m, float3 eye, float fog_density) {
    const float3 v = normalize(eye - s.p);
    float3 sum = float3(0.0f, 0.0f, 0.0f);
    for (uint j = primary_count; j < count; ++j) sum += tl_punctual(lights[j], s, v, m, eye, fog_density);
    const uint slot = m.dirlight_mask & ~0x80u;
    if (slot < level_slots) {
        const RuntimeLight l = lights[count + slot];
        if (!rt_masked_out(l, RT_LIGHTS_STATIC, m.light_mask << 16)) {
            const float fog = (l.flags & RT_FOG) != 0u ? exp(-fog_density * length(eye - s.p)) : 1.0f;
            sum += fog * l.colour * tl_diffuse(s, l.pos, v, l.flags);
        }
    }
    return sum;
}

#endif
