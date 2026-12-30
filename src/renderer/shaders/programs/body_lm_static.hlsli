// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// The lightmapped static composite bodies beside 6a7cc75817 (sps_lm_static_detail): included by their modules.
#ifndef SPB_LM_STATIC
#define SPB_LM_STATIC

// Body a512b14e21 (ps_011B367228991579_e000_8473c52d4d35.ll): 6a7cc75817's code with the albedo darkened by a
// second map at uv / 2, diffuse.rgb - map.rgb * 0.08 (:852-857). k 0 = composite_diffuse, 1 = composite_specular,
// 2 = composite_components, 3 = composite_normals, 4 = the wave normal (uv / 2), 5 = the albedo detail (uv / 2).
float4 spb_lm_static_albedo_detail(VSOut i, MaterialPass p) {
    const BplFrame f = bpl_frame(i);
    const float2 half_uv = i.uv * 0.5f;
    const float3 n = bpl_detail_normal(f, bp_tex(p, 3u, i.uv).rg, bp_tex(p, 4u, half_uv).rg);
    BplSurface s = bpl_composite_surface(i, p, n);
    s.albedo = s.albedo - bp_tex(p, 5u, half_uv).rgb * 0.0799999982f;
    return bpl_composite_lit(i, f, s, float3(0.0f, 0.0f, 0.0f), sps_dir_light(i, s, camera_pos, bpl_dir_occ(i)));
}

#endif
