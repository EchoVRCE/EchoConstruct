// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=90cc4648c70c fn=sp_90cc4648c70c
// @slots 23,25,24,22,20
// @param 0 0 layer0_emissive_intensity
// @param 4 0 layer0_emissive_tint_color
// @param 5 1 layer0_emissive_tint_color
// @param 6 2 layer0_emissive_tint_color
// @oracle set=2DD0BC4307231F07 element=0 model=vlit live=1
#include "body_volume_decal.hlsli"
// dd4d81644c27's body on ps_2DD0BC4307231F07_e000_90cc4648c70c.ll with every map at (u, 2v) (:221) and COLOR
// moved from the albedo to the emissive map x COLOR.rgb x intensity x tint^2.2 (:272-297). k 0 normals, 1 emissive, 2 albedo, 3 specular,
// 4 components.
float4 sp_90cc4648c70c(VSOut i, MaterialPass p) {
    i.uv.y *= 2.0f;
    const BplFrame f = bpl_frame(i);
    SpvSurface s = spb_vlit_decal_composite(i, p, f, 0u, 2u, 3u, 4u);
    s.albedo = bp_tex(p, 2u, i.uv).rgb;
    const float3 tint = bpl_pow22(float3(bp_matparam(p, 16u), bp_matparam(p, 20u), bp_matparam(p, 24u)));
    s.emissive = bp_tex(p, 1u, i.uv).rgb * i.vtxcol * bp_matparam(p, 0u) * tint;
    return spb_vlit_decal_lit(i, f, s, spb_vlit_decal_metal_keep(p, 4u, i));
}
