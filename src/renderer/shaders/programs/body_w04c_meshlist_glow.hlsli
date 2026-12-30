// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// The celebration rooms' glowing mesh-list bodies (45f9f01e3a, 0a1a39ed13): included by their modules.
#ifndef SPB_W04C_MESHLIST_GLOW
#define SPB_W04C_MESHLIST_GLOW

// ps_9CFD3EF99A0EA9BD_e000_059f698e3ffc.ll:766-1004; e30c0c60296e (0a1a39ed13) differs only in its slots and glow
// colour. 40927fc189's mesh-list template (spl3_lm_meshlist_paint) with the paint layer cut down to a normal map:
// w = sat(BLEND.x - sat(mask * 0.75 + 0.32)) lays it over the wave-detailed composite normal, raises cavity and
// metal_keep to 1 and glows `glow` between 2 m and 35 m from the eye (the decal accumulator's seed).
// k 0-3 = composite diffuse, specular, components, normals; 4 = wave (uv / 2); 5 = mask; 6 = layer normals.
float4 spb_w04c_meshlist_glow(VSOut i, MaterialPass p, float3 glow) {
    const BplFrame f = bpl_frame(i);
    const float3 ts = bpl_detail_ts(bp_tex(p, 3u, i.uv).rg, bp_tex(p, 4u, i.uv * 0.5f).rg);
    const float2 n2 = bpl_unpack_xy(bp_tex(p, 6u, i.uv).rg);
    const float w = saturate(i.blend.x - saturate(bp_tex(p, 5u, i.uv).r * 0.75f + 0.319999993f));
    BplSurface s = bpl_composite_surface(i, p, spl3_ts_to_world(f, lerp(ts, float3(n2, bpl_unpack_z(n2)), w)));
    s.cavity = lerp(s.cavity, 1.0f, w);
    s.metal_keep = lerp(s.metal_keep, 1.0f, w);
    const float fade = saturate((f.dist - 2.0f) * 0.333333343f) * (1.0f - saturate((f.dist - 30.0f) * 0.200000003f));
    return bpl_composite_lit(i, f, s, glow * (fade * w), spl3_meshlist_dir_light(i, s, camera_pos, bpl_dir_occ(i)));
}

#endif
