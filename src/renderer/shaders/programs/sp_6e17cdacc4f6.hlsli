// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=6e17cdacc4f6 fn=sp_6e17cdacc4f6
// @slots 27,28,29,30,26
// @param 0 0 layer2_blend_mask_offset
// @param 1 0 layer0_emissive_intensity
// @param 4 0 layer1_emissive_tint_color
// @param 5 1 layer1_emissive_tint_color
// @param 6 2 layer1_emissive_tint_color
// @param 8 0 layer1_emissive_intensity
// @param 12 0 layer0_emissive_tint_color
// @param 13 1 layer0_emissive_tint_color
// @param 14 2 layer0_emissive_tint_color
// @oracle set=4A2D00FF0E80F5AF element=0 model=static live=1
// The payload's eye (ps_4A2D00FF0E80F5AF_e000_6e17cdacc4f6.ll:761-926): 9ab9c79b2b5c's composite lighting on a
// map-less surface. Layer 2 (m = sat(BLEND.y) sat(mask + offset)) blends the whole surface toward rough black and
// the normal toward +Z; layer 1 adds its glow at 0.5 sat(BLEND.x). The decal clusters stay empty in the oracle.
// k 0 = eye colour (x COLOR), 1 = eye normals, 2 = the layer 2 mask, 3 = edge emissive, 4 = pupil emissive.
#include "body_lm_static_layers.hlsli"
float4 sp_6e17cdacc4f6(VSOut i, MaterialPass p) {
    const BplFrame f = bpl_frame(i);
    const float m2 = saturate(i.blend.y) * saturate(bp_matparam(p, 0u) + bp_tex(p, 2u, i.uv).x);
    const float keep = 1.0f - m2;
    const float glow1 = saturate(i.blend.x) * 0.5f;
    const float3 base = bp_tex(p, 0u, i.uv).rgb * i.vtxcol;
    const float3 tint0 = float3(bp_matparam(p, 48u), bp_matparam(p, 52u), bp_matparam(p, 56u));
    const float3 tint1 = float3(bp_matparam(p, 16u), bp_matparam(p, 20u), bp_matparam(p, 24u));
    const float3 e0 = bp_matparam(p, 4u) * bp_tex(p, 3u, i.uv).rgb * bpl_pow22(tint0);
    const float3 e1 = bp_matparam(p, 32u) * bp_tex(p, 4u, i.uv).rgb * bpl_pow22(tint1) * glow1;

    BplSurface s;
    s.albedo = base * keep;
    s.spec = (0.0250000004f - base * 0.0250000004f + base * 0.100000001f) * keep;
    s.spec_a = keep * 0.100000001f;
    s.rough = keep * 0.189999998f + m2 * 0.447210014f;
    s.cavity = 1.0f;
    s.metal_keep = keep * (glow1 + 1.0f) + m2;
    s.n = bpl_mapped_normal_k(f, bp_tex(p, 1u, i.uv).rg, keep);
    return bpl_composite_lit(i, f, s, (e0 + e1) * keep, sps_dir_light(i, s, camera_pos, bpl_dir_occ(i)));
}
