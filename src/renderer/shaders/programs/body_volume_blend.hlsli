// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// Body 0dc0f0ffbf (G-LIT-LM-VOL-REFL-MP-1T; ps_C4C691E8182BB68B_e000_dde414b531e9.ll:721-775, 3136-3149): a
// translucent, volume-lit emissive. Included by its module.
#ifndef SPB_VOLUME_BLEND
#define SPB_VOLUME_BLEND

#include "body_volume_lit.hlsli"

// sat(BLEND.x) = b fades a dark, glossy surface in: albedo COLOR.rgb x 0.024 b, grey F0 0.317 b at level 0.502 b,
// roughness 0.447 -> 0.150, and the emissive map at (u, v + layer1_emissive_map_voffset), tinted, x
// layer1_emissive_intensity x b. No normal map, AO or diffuse / probe gain (all 1). Alpha lerps the mask alpha^2.2 (b = 0)
// to COLOR.a x emissive alpha^2.2 (b = 1); discard at <= 1e-4. ef40's lighting and fog with the punctual and directional lights gated on flag 0x10, not 0x8,
// clamped to 11000.
// k 0 mask, 1 emissive. The stock reads the mask through its second sampler; bp_tex has only the base sampler.
float4 spb_vlit_blend_emissive(VSOut i, MaterialPass p, float2 tint_gb) {
    const BplFrame f = bpl_frame(i);
    const float mask = bp_tex(p, 0u, i.uv).a;
    const float4 e = bp_tex(p, 1u, float2(i.uv.x, bp_matparam(p, 0u) + i.uv.y));
    const float intensity = bp_matparam(p, 4u);
    const float b = saturate(i.blend.x);
    const float alpha = (1.0f - b) * saturate(bpl_pow22(mask)) + b * saturate(i.vtxalpha * bpl_pow22(e.a));
    if (alpha <= 9.99999975e-05f) discard;
    SpbVlitSurface v;
    v.s.albedo = i.vtxcol * 0.0242395271f * b;
    v.s.spec = b * 0.317348838f;
    v.s.spec_a = b * 0.502099991f;
    v.s.rough = max((1.0f - b) * 0.447210014f + b * 0.150199994f, 0.00100000005f);
    v.s.cavity = 1.0f;
    v.s.metal_keep = 1.0f;
    v.s.n = f.n0;
    v.emissive = float3(intensity * e.r, e.g * tint_gb.x * intensity, e.b * tint_gb.y * intensity) * b;
    v.ao = 1.0f;
    return float4(min(spb_vlit_lit(i, f, v, RT_LIGHTS_VOLUME).rgb, 11000.0f), max(alpha, 0.0f));
}

#endif
