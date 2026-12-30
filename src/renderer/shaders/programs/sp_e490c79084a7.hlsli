// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=e490c79084a7 fn=sp_e490c79084a7
// @slots 27,25,29,28,30
// @param 0 0 layer0_emissive_intensity
// @param 4 0 layer0_emissive_tint_color
// @param 5 1 layer0_emissive_tint_color
// @param 6 2 layer0_emissive_tint_color
// @oracle set=69309840A5FB6097 element=0 model=static live=1
#include "body_lm_static_layers.hlsli"
// ps_69309840A5FB6097_e000_e490c79084a7.ll: 6ccf743a62's surface and lighting (spb_lm_static_emissive_v2) raised by
// b = sat(BLEND.x) (:762-866). Every map at uv; the mapped normal's z gains b before normalising; roughness gains
// 0.4472 b, cavity and metal_keep b; the emissive map is not multiplied by COLOR, which instead adds
// b x COLOR.rgb x (1, 0.0619, 0.00259). The SG, probe and every light's specular lobe are scaled by 1 + b (:2860,
// :3321, :4155, :4210-4212), and there is no perframe fog. k 0-4 as in spb_lm_static_emissive_v2_k. The decal
// clusters stay empty in the oracle: the decal term and its edits to the surface are not checked.
float4 sp_e490c79084a7(VSOut i, MaterialPass p) {
    const BplFrame f = bpl_frame(i);
    const float b = saturate(i.blend.x);
    const float2 xy = bpl_unpack_xy(bp_tex(p, 3u, i.uv).rg);
    const float3 nw = xy.x * f.t + xy.y * f.b + (b + bpl_unpack_z(xy)) * f.n0;
    BplSurface s = bpl_composite_surface_at(i, p, i.uv, nw * rsqrt(dot(nw, nw)));
    s.rough += 0.447210014f * b;
    s.cavity += b;
    s.metal_keep += b;
    const float3 tint = bpl_pow22(float3(bp_matparam(p, 16u), bp_matparam(p, 20u), bp_matparam(p, 24u)));
    const float3 emissive = bp_tex(p, 4u, i.uv).rgb * bp_matparam(p, 0u) * tint +
                            b * i.vtxcol * float3(1.0f, 0.0619075000f, 0.00258585252f);
    const float spec_scale = 1.0f + b;
    const float3 dir_light = sps_dir_light(i, s, camera_pos, bpl_dir_occ(i), spec_scale);
    return bpl_composite_lit(i, f, s, emissive, dir_light, spec_scale, false);
}
