// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=240ec3d6cc4e fn=sp_240ec3d6cc4e
// @slots 24,22,21,23,26
// @oracle set=DED2ACA97F111281 element=0 model=volume live=1
// 02a793dfb862's spv_decal_composite_lit on ps_DED2ACA97F111281_e000_240ec3d6cc4e.ll with every map at (u, 2v)
// (:220) and the emissive map x COLOR.rgb in place of x 5 (:271-273). Slots traced per sample site.
float4 sp_240ec3d6cc4e(VSOut i, MaterialPass p) {
    i.uv.y *= 2.0f;
    return spv_decal_composite_lit(i, p, bp_tex(p, 4u, i.uv).rgb * i.vtxcol);
}
