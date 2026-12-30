// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=19240fa9be2b fn=sp_19240fa9be2b
// @slots 27,28,25,26,34,31,32
// @oracle set=62787FA6BBF1E293 element=0 model=static live=1
// 89ef13630939's lightmapped static composite (sps_lm_static_detail) on ps_62787FA6BBF1E293_e000_19240fa9be2b.ll: the
// detail normal (k 4 at uv / 2) at full strength, not 0.05 (:770-801); the diffuse less 0.03 x the cross mask (k 5 at
// uv / 2, :827-861); the channel emissive (k 6) at (u / 2 - 4.37e-8 t, (v - t) / 2), t = k_time0_x, scaled by
// (1, 0.2632, 0.4648) as the decal loop's initial emissive (:832-856, :1790-1792); no perframe fog (89ef :4203-4261).
// k 0 = composite_diffuse, 1 = composite_specular, 2 = composite_components, 3 = composite_normals,
// 4 = channel_solid_nml, 5 = tile_cross_msk, 6 = tile_channel_emi.
float4 sp_19240fa9be2b(VSOut i, MaterialPass p) {
    const BplFrame f = bpl_frame(i);
    const float2 half_uv = i.uv * 0.5f;
    const float3 n = bpl_detail_normal_k(f, bp_tex(p, 3u, i.uv).rg, bp_tex(p, 4u, half_uv).rg, 1.0f);
    BplSurface s = bpl_composite_surface(i, p, n);
    s.albedo -= bp_tex(p, 5u, half_uv).rgb * 0.0299999993f;
    const float3 channel = bp_tex(p, 6u, float2(half_uv.x - shader_time * 4.37113883e-08f, (i.uv.y - shader_time) * 0.5f)).rgb;
    const float3 emissive = channel * float3(1.0f, 0.263174653f, 0.464740664f);
    return bpl_composite_lit(i, f, s, emissive, sps_dir_light(i, s, camera_pos, bpl_dir_occ(i)), 1.0f, false);
}
