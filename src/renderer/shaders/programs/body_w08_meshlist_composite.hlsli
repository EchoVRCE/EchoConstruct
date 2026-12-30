// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// The celebration rooms' plain composite mesh-list body (25a4763b8c): included by its modules.
#ifndef SPB_W08_MESHLIST_COMPOSITE
#define SPB_W08_MESHLIST_COMPOSITE

// ps_54064704A78A58A3_e000_17ff67167a37.ll: 45f9f01e3a's mesh-list template (spb_w04c_meshlist_glow) without the
// layer, so no BLEND input and no glow: the wave-detailed composite normal (wave at uv / 2), the composite surface,
// lit through the row's TEXCOORD4 page and reflectioncb. Its other four PSs differ only in their slots.
// k 0-3 = composite diffuse, specular, components, normals; 4 = wave.
float4 spb_w08_meshlist_composite(VSOut i, MaterialPass p) {
    const BplFrame f = bpl_frame(i);
    const float3 ts = bpl_detail_ts(bp_tex(p, 3u, i.uv).rg, bp_tex(p, 4u, i.uv * 0.5f).rg);
    const BplSurface s = bpl_composite_surface(i, p, spl3_ts_to_world(f, ts));
    return bpl_composite_lit(i, f, s, float3(0.0f, 0.0f, 0.0f),
                             spl3_meshlist_dir_light(i, s, camera_pos, bpl_dir_occ(i)));
}

#endif
