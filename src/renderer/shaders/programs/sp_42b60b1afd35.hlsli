// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=42b60b1afd35 fn=sp_42b60b1afd35
// @slots 22,28,29,23,30,25,21,27,26,33,34
// @oracle set=D31CFBD838F52B85 element=0 model=dynlit3 live=1
// 9838c4cdf006's lighting on a translucent two-layer surface (ps_D31CFBD838F52B85_e000_42b60b1afd35.ll:799-1069).
// Layer 0 is empty (black, no F0, rough 0.44721, alpha = alpha map^2.2) and layer 1 fades in at
// w = sat(BLEND.x - sat(mask(u, 4v) x 0.495)), its normal from flat; layer 2 covers both at sat(BLEND.y).
// Alpha = that blend of the alphas, discarded at <= 1e-4 (:1061-1068); no velocity target (template :4419-4469).
// k 0-3 = layer 1 diffuse, specular, components, normals; 4 = wave; 5-8 = layer 2's four; 9 = mask; 10 = alpha map.
#include "body_layer_surfaces.hlsli"
float4 sp_42b60b1afd35(VSOut i, MaterialPass p) {
    const BplFrame f = bpl_frame(i);
    const float2 wave = bp_tex(p, 4u, i.uv * 0.5f).rg;
    const float w = saturate(i.blend.x - saturate(bp_tex(p, 9u, i.uv * float2(1.0f, 4.0f)).x * 0.495000005f));
    const float y = saturate(i.blend.y);
    const float3 n1 = lerp(float3(0.0f, 0.0f, 1.0f), bpl_detail_ts(bp_tex(p, 3u, i.uv).rg, wave), w);
    const float3 n2 = bpl_detail_ts(bp_tex(p, 8u, i.uv).rg, wave);

    const float4 diff1 = bp_tex(p, 0u, i.uv);
    const float4 spec1 = bp_tex(p, 1u, i.uv);
    const float4 comp1 = bp_tex(p, 2u, i.uv);
    const float4 diff2 = bp_tex(p, 5u, i.uv);
    const float4 spec2 = bp_tex(p, 6u, i.uv);
    const float4 comp2 = bp_tex(p, 7u, i.uv);
    const float alpha0 = saturate(pow(saturate(bp_tex(p, 10u, i.uv).a), 2.20000005f));

    BplSurface s;
    s.albedo = lerp(diff1.rgb * w, diff2.rgb, y);
    s.spec = lerp(spec1.rgb * spec1.a * w, spec2.rgb * spec2.a, y);
    s.spec_a = lerp(spec1.a * w, spec2.a, y);
    s.rough = lerp(lerp(0.447210014f, comp1.x, w), comp2.x, y);
    s.cavity = lerp(lerp(1.0f, comp1.y, w), comp2.y, y);
    s.metal_keep = lerp(lerp(1.0f, saturate(1.0f - comp1.z), w), saturate(1.0f - comp2.z), y);
    s.n = spl3_ts_to_world(f, lerp(n1, n2, y));
    const float alpha = lerp(lerp(alpha0, diff1.a, w), diff2.a, y);
    if (alpha <= 9.99999975e-05f) discard;   // fcmp ugt: NaN keeps the pixel
    return float4(spd3_volume_radiance(i, f, s, float3(0.0f, 0.0f, 0.0f), RT_LIGHTS_STATIC), max(alpha, 0.0f));
}
