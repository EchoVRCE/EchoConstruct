// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=b4a3d1ac0318 fn=sp_b4a3d1ac0318
// @slots 20,21,24,22
// @param 0 0 layer0_emissive_intensity
// @param 4 0 layer0_emissive_tint_color
// @param 5 1 layer0_emissive_tint_color
// @param 6 2 layer0_emissive_tint_color
// @oracle set=54CADE31195D7B21 element=0 model=vlit live=1
#include "body_volume_decal.hlsli"
// dd4d81644c27's body on ps_54CADE31195D7B21_e000_b4a3d1ac0318.ll with every map at (u, 2v) (:216), no
// emissive map and COLOR moved from the albedo to emissive = intensity x COLOR.rgb x tint^2.2 (:263-286). k 0 normals, 1 albedo, 2 specular,
// 3 components.
float4 sp_b4a3d1ac0318(VSOut i, MaterialPass p) {
    i.uv.y *= 2.0f;
    const BplFrame f = bpl_frame(i);
    SpvSurface s = spb_vlit_decal_composite(i, p, f, 0u, 1u, 2u, 3u);
    s.albedo = bp_tex(p, 1u, i.uv).rgb;
    const float3 tint = bpl_pow22(float3(bp_matparam(p, 16u), bp_matparam(p, 20u), bp_matparam(p, 24u)));
    s.emissive = bp_matparam(p, 0u) * i.vtxcol * tint;
    return spb_vlit_decal_lit(i, f, s, spb_vlit_decal_metal_keep(p, 3u, i));
}
