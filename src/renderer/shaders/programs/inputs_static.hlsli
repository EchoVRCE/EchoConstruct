// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// The engine inputs of the static-mesh programs (model=static) beyond the bpl_ accessors of
// backdrop_programs_lit.hlsli. The scene's definitions read scene.hlsl's resources; the oracle's model
// (recon/scene_backdrop/oracle/oracle_model_static.py) defines the same functions under BP_ORACLE.
#ifndef BP_ORACLE
// k_primary_dir_light (perframecb @880): the preview's runtime_lights[0, rt_primary_count); none when the level has
// no primary directional light, as the engine's flags-0 record gates every surface out.
bool sps_has_primary() { return rt_primary_count != 0u; }
RuntimeLight sps_primary_light() { return runtime_lights[0]; }
// transformcb.k_primary_dir_light_idx: the engine writes it per draw, the preview per frame (rt_primary_slot).
uint sps_primary_slot() { return rt_primary_slot; }
// The primary light's shadow strength above 0 (direction_shadowstrength.y): the preview draws cascades exactly then.
bool sps_primary_cascaded() { return csm_count != 0u; }
// The cascades' 4-moment shadow for k_cascade_mats[0], unstaggered, edges unblended (cascade_term.hlsli).
float sps_primary_cascade_shadow(VSOut i, float dir_occ) { return csm_primary_shadow(i.world, dir_occ); }
#endif
#include "body_layer_surfaces.hlsli"

// k_primary_dir_light where `reaches` lets it through (the else branch below).
// `spec_scale` scales its specular lobe and `gate` replaces flag 0x8, as in sps_dir_light.
float3 spl3_primary_dir_light(VSOut i, BplSurface s, float3 eye, float dir_occ, bool reaches, float spec_scale = 1.0f,
                              uint gate = RT_LIGHTS_STATIC) {
    if (!sps_has_primary()) return float3(0.0f, 0.0f, 0.0f);
    const RuntimeLight l = sps_primary_light();
    if (rt_masked_out(l, gate, i.lpidx) || !reaches) return float3(0.0f, 0.0f, 0.0f);
    const float shadow = sps_primary_cascaded() ? sps_primary_cascade_shadow(i, dir_occ) : rt_unshadowed_primary(l, dir_occ);
    return bpl_dir_light_shade_ao(i, s, eye, l, shadow, float2(1.0f, spec_scale));
}

// ps_61F0419D146AB989_e000_89ef13630939.ll:3363-4000. The static path's directional light, by LPIDX's dl byte
// (bits 8-15). dl >= 0x80: the level table's entry dl & 0x7F, DirOcc where its flag 0x80 asks. Else
// k_primary_dir_light, through the cascades where it casts them (else DirOcc where flag 0x80 asks), reaching the
// surface when k_primary_dir_light_idx is -1 or names one of dl's bits. Both are gated by flag 0x8 and the light mask.
// `spec_scale` scales the specular lobe (e490c79084a7: 1 + sat(BLEND.x)); `gate` replaces flag 0x8 (the translucent
// arena discs, 08dbca9a9519, take 0x10).
float3 sps_dir_light(VSOut i, BplSurface s, float3 eye, float dir_occ, float spec_scale = 1.0f,
                     uint gate = RT_LIGHTS_STATIC) {
    const uint dl = (i.lpidx >> 8) & 0xFFu;
    if ((dl & 0x80u) != 0u) {
        const uint slot = dl & 0x7Fu;
        if (slot >= bpl_level_slots()) return float3(0.0f, 0.0f, 0.0f);
        const RuntimeLight l = bpl_level_light(slot);
        if (rt_masked_out(l, gate, i.lpidx)) return float3(0.0f, 0.0f, 0.0f);
        return bpl_dir_light_shade_ao(i, s, eye, l, rt_unshadowed_primary(l, dir_occ), float2(1.0f, spec_scale));
    }
    return spl3_primary_dir_light(i, s, eye, dir_occ, rt_primary_reaches(i.lpidx, sps_primary_slot()), spec_scale, gate);
}

// sps_dir_light through bpl_dir_light_shade_aniso (efcdbd038268's directional light).
float3 sps_dir_light_aniso(VSOut i, BplSurface s, float3 eye, float dir_occ, float spec_scale, uint gate, float4 aniso) {
    const uint dl = (i.lpidx >> 8) & 0xFFu;
    if ((dl & 0x80u) != 0u) {
        const uint slot = dl & 0x7Fu;
        if (slot >= bpl_level_slots()) return float3(0.0f, 0.0f, 0.0f);
        const RuntimeLight l = bpl_level_light(slot);
        if (rt_masked_out(l, gate, i.lpidx)) return float3(0.0f, 0.0f, 0.0f);
        return bpl_dir_light_shade_aniso(i, s, eye, l, rt_unshadowed_primary(l, dir_occ), float2(1.0f, spec_scale), aniso);
    }
    if (!sps_has_primary()) return float3(0.0f, 0.0f, 0.0f);
    const RuntimeLight l = sps_primary_light();
    if (rt_masked_out(l, gate, i.lpidx) || !rt_primary_reaches(i.lpidx, sps_primary_slot())) return float3(0.0f, 0.0f, 0.0f);
    const float shadow = sps_primary_cascaded() ? sps_primary_cascade_shadow(i, dir_occ) : rt_unshadowed_primary(l, dir_occ);
    return bpl_dir_light_shade_aniso(i, s, eye, l, shadow, float2(1.0f, spec_scale), aniso);
}

// The lightmapped static template (8C71's composite surface and detail normal, the wave map at uv / 2) lit through
// LPIDX: k 0 = composite_diffuse, 1 = composite_specular, 2 = composite_components, 3 = composite_normals,
// 4 = cmn_variation_paint_a_wave_nml.
float4 sps_lm_static_detail(VSOut i, MaterialPass p) {
    const BplFrame f = bpl_frame(i);
    const float3 n = bpl_detail_normal(f, bp_tex(p, 3u, i.uv).rg, bp_tex(p, 4u, i.uv * 0.5f).rg);
    const BplSurface s = bpl_composite_surface(i, p, n);
    return bpl_composite_lit(i, f, s, float3(0.0f, 0.0f, 0.0f), sps_dir_light(i, s, camera_pos, bpl_dir_occ(i)));
}

// ca5cd8a944a9's parallax occlusion (ps_2AE33372076D89B1_e000_ca5cd8a944a9.ll:749-878): the height map k_height
// marched along the tangent-space view, depth scale 0.005, 4 taps an iteration and 4-24 iterations by the view's
// grazing angle; faded out between the height map's LOD 4 and 6. A hit interpolates between the hit tap and the one
// before it. Of several hits in one iteration taps 2, 3, 4 win in that order over tap 1, as the stock's selects do.
float2 sps_parallax_uv(VSOut i, MaterialPass p, BplFrame f, uint k_height) {
    const float vt = dot(f.v, f.t);
    const float vb = dot(f.v, f.b);
    const float vn = dot(f.v, f.n0);
    const float lod = bp_tex_lod(p, k_height, i.uv);
    const float2 offset = float2(vt, vb) * 0.00499999989f * rsqrt(vt * vt + vb * vb) * (sqrt(1.0f - vn * vn) / vn);
    const float fade = saturate(1.0f - (lod - 4.0f) * 0.5f);
    const uint iterations = fade <= 9.99999975e-05f ? 0u : (uint)(saturate(1.0f - vn) * 20.0f + 4.0f);
    float2 hit_uv = i.uv;
    if (iterations != 0u) {
        const float step = 0.25f / (float)iterations;
        const float2 duv = step * offset;
        float2 uv = i.uv;
        float depth = 1.0f;
        float last_h = 1.0f;
        for (uint it = 0u; it < iterations; ++it) {
            const float2 uv1 = uv - duv;
            const float2 uv2 = uv - duv * 2.0f;
            const float2 uv3 = uv - duv * 3.0f;
            const float2 uv4 = uv - duv * 4.0f;
            const float d1 = depth - step;
            const float d2 = depth - step * 2.0f;
            const float d3 = depth - step * 3.0f;
            const float d4 = depth - step * 4.0f;
            const float h1 = bp_tex_level(p, k_height, uv1, lod).x;
            const float h2 = bp_tex_level(p, k_height, uv2, lod).x;
            const float h3 = bp_tex_level(p, k_height, uv3, lod).x;
            const float h4 = bp_tex_level(p, k_height, uv4, lod).x;
            if (h1 >= d1 || h2 >= d2 || h3 >= d3 || h4 >= d4) {
                float before = last_h, d = d1, h = h1;
                if (h4 >= d4) { before = h3; d = d4; h = h4; }
                if (h3 >= d3) { before = h2; d = d3; h = h3; }
                if (h2 >= d2) { before = h1; d = d2; h = h2; }
                const float above = d + step - before;
                const float below = d - h;
                const float t = (above * d - (d + step) * below) / (above - below);
                hit_uv = i.uv - (1.0f - t) * offset;
                break;
            }
            uv = uv4;
            depth = d4;
            last_h = h4;
            hit_uv = uv;
        }
    }
    return i.uv + saturate(fade) * (hit_uv - i.uv);
}

// ca5cd8a944a9: sps_lm_static_detail with the composite maps read at the parallax uv and the wave map (still at the
// mesh uv / 2) at strength 0.46, not 0.05 (:906-910). k 5 = the height map.
float4 sps_lm_static_detail_parallax(VSOut i, MaterialPass p) {
    const BplFrame f = bpl_frame(i);
    const float2 uv = sps_parallax_uv(i, p, f, 5u);
    const float3 n = bpl_detail_normal_k(f, bp_tex(p, 3u, uv).rg, bp_tex(p, 4u, i.uv * 0.5f).rg, 0.460000008f);
    const BplSurface s = bpl_composite_surface_at(i, p, uv, n);
    return bpl_composite_lit(i, f, s, float3(0.0f, 0.0f, 0.0f), sps_dir_light(i, s, camera_pos, bpl_dir_occ(i)));
}

// ps_1DA7122902BA64F3_e000_e52f97dcc540.ll:747-1000. sps_lm_static_detail under a vertex-painted coat:
// m = sat(BLEND.x - sat(mask.r * 0.75 + 0.32)) takes the detail normal toward the coat's normal map, cavity and
// metal_keep toward 1, and adds `tint` m, faded in from 2 m to 5 m and out from 30 m to 35 m. k 5 = mask, 6 = coat
// normals; `tint` is the body's literal (its sRGB-to-linear pow(0, 2.2) components are 0).
float4 sps_lm_static_coat(VSOut i, MaterialPass p, float3 tint) {
    const BplFrame f = bpl_frame(i);
    const float m = saturate(i.blend.x - saturate(bp_tex(p, 5u, i.uv).r * 0.75f + 0.319999993f));
    const float3 detail = bpl_detail_ts(bp_tex(p, 3u, i.uv).rg, bp_tex(p, 4u, i.uv * 0.5f).rg);
    const float2 cxy = bpl_unpack_xy(bp_tex(p, 6u, i.uv).rg);
    const float3 nt = (1.0f - m) * detail + m * float3(cxy, bpl_unpack_z(cxy));
    const float3 n = nt.x * f.t + nt.y * f.b + nt.z * f.n0;
    BplSurface s = bpl_composite_surface(i, p, n * rsqrt(dot(n, n)));
    s.cavity = (1.0f - m) * s.cavity + m;
    s.metal_keep = (1.0f - m) * s.metal_keep + m;
    const float fade = (1.0f - saturate((f.dist - 30.0f) * 0.200000003f)) * saturate((f.dist - 2.0f) * 0.333333343f);
    return bpl_composite_lit(i, f, s, fade * tint * m, sps_dir_light(i, s, camera_pos, bpl_dir_occ(i)));
}

// ps_DC96F8339CCD7D6B_e000_ccb8c4e2c9b6.ll:770-975. The painted coat with its own colour: m = sat((BLEND.x - sat(mask.r))
// * 22.2) takes the normal to the coat's (as sps_lm_static_coat), cavity and metal_keep toward 1, and 0.105 m of
// albedo, specular, specular.a and roughness to the coat's: albedo 0.58 c, specular (s - s c) 0.12 + s c with
// c = coat colour * vertex COLOR and s = coat specular map * 8.1e-6, specular.a 0.000861, roughness 0.10038.
// k 5 = mask, 6 = coat normals, 7 = coat colour, 8 = coat specular. No emissive.
float4 sps_lm_static_color_coat(VSOut i, MaterialPass p) {
    const BplFrame f = bpl_frame(i);
    const float m = saturate((i.blend.x - saturate(bp_tex(p, 5u, i.uv).r)) * 22.2222214f);
    const float3 detail = bpl_detail_ts(bp_tex(p, 3u, i.uv).rg, bp_tex(p, 4u, i.uv * 0.5f).rg);
    const float2 cxy = bpl_unpack_xy(bp_tex(p, 6u, i.uv).rg);
    const float3 nt = (1.0f - m) * detail + m * float3(cxy, bpl_unpack_z(cxy));
    const float3 n = nt.x * f.t + nt.y * f.b + nt.z * f.n0;
    BplSurface s = bpl_composite_surface(i, p, n * rsqrt(dot(n, n)));
    const float3 c = bp_tex(p, 7u, i.uv).rgb * i.vtxcol;
    const float3 sm = bp_tex(p, 8u, i.uv).rgb * float3(8.13736369e-06f, 7.99898226e-06f, 8.13736369e-06f);
    const float3 coat_spec = (sm - sm * c) * 0.119999997f + sm * c;
    const float w = m * 0.104999997f;
    s.albedo = (1.0f - w) * s.albedo + c * 0.581627309f * w;
    s.spec = s.spec * (1.0f - w) + w * coat_spec;
    s.spec_a = (1.0f - w) * s.spec_a + m * 0.000860999979f;
    s.rough = (1.0f - w) * s.rough + m * 0.100379996f;
    s.cavity = (1.0f - m) * s.cavity + m;
    s.metal_keep = (1.0f - m) * s.metal_keep + m;
    return bpl_composite_lit(i, f, s, float3(0.0f, 0.0f, 0.0f), sps_dir_light(i, s, camera_pos, bpl_dir_occ(i)));
}

// bpl_detail_ts with the detail map scaled to `scale` x `scale` x scale / 2 around +Z (bpl_detail_ts: 0.1).
float3 spl3_detail_ts(float2 base_rg, float2 detail_rg, float scale) {
    const float2 bxy = bpl_unpack_xy(base_rg);
    const float3 base = float3(bxy, bpl_unpack_z(bxy));
    const float2 dxy = bpl_unpack_xy(detail_rg);
    const float half_scale = scale * 0.5f;
    const float3 d = float3(detail_rg * scale - half_scale, (bpl_unpack_z(dxy) - 1.0f) * half_scale + 1.0f);
    const float s = sqrt((base.z + 1.0f) * 2.0f);
    const float2 q = float2(-base.y, base.x) / s;
    const float w = (base.z + 1.0f) / s;
    const float k = w * w - dot(q, q);
    const float qd = dot(q, d.xy);
    return float3(2.0f * q.x * qd + q.y * d.z * 2.0f * w + k * d.x,
                  2.0f * q.y * qd - q.x * d.z * 2.0f * w + k * d.y,
                  k * d.z + 2.0f * w * (q.x * d.y - q.y * d.x));
}


// sps_lm_static_detail with the wave map at `detail_uv` and scale `detail_scale`
// (ps_12969F08BA5CA089_e000_032390f38738.ll:742-775: uv and 0.06).
float4 spl3_lm_static_detail_at(VSOut i, MaterialPass p, float2 detail_uv, float detail_scale) {
    const BplFrame f = bpl_frame(i);
    const float3 n = spl3_ts_to_world(f, spl3_detail_ts(bp_tex(p, 3u, i.uv).rg, bp_tex(p, 4u, detail_uv).rg, detail_scale));
    const BplSurface s = bpl_composite_surface(i, p, n);
    return bpl_composite_lit(i, f, s, float3(0.0f, 0.0f, 0.0f), sps_dir_light(i, s, camera_pos, bpl_dir_occ(i)));
}

// ps_1D11FEC837039DE5_e000_c72e102c641d.ll:786-1100. Two composite layers blended by BLEND.x against a mask at
// uv * (0.5, 0.125), each detailed by the wave map at uv / 2; BLEND.y against a second mask lays a third normal
// over them, raises cavity and metal_keep to 1 and glows teal between 2 m and 35 m from the eye.
// k 0-3 = layer0 diffuse, specular, components, normals; 4 = wave; 5-8 = layer1's four; 9 = layer1 mask;
// 10 = layer2 mask; 11 = layer2 normals. bb65d4d044 (b0b428f4a366) is the same code glowing `glow` = orange.
// The _k form takes the layer1 mask's uv scale and its raise and gain (BLEND.x's weight, spb_blend3_surface).
float4 spl3_lm_static_blend3_glow_k(VSOut i, MaterialPass p, float3 glow, float2 mask_scale, float raise, float gain) {
    const BplFrame f = bpl_frame(i);
    float w2;
    const BplSurface s = spb_blend3_surface(i, p, f, mask_scale, raise, gain, w2);
    const float fade = saturate((f.dist - 2.0f) * 0.333333343f) * (1.0f - saturate((f.dist - 30.0f) * 0.200000003f));
    return bpl_composite_lit(i, f, s, glow * (fade * w2), sps_dir_light(i, s, camera_pos, bpl_dir_occ(i)));
}
float4 spl3_lm_static_blend3_glow(VSOut i, MaterialPass p, float3 glow) {
    const BplFrame f = bpl_frame(i);
    float w2;
    const BplSurface s = spb_blend3_surface(i, p, f, float2(0.5f, 0.125f), 0.0f, 1.33333337f, w2);
    const float fade = saturate((f.dist - 2.0f) * 0.333333343f) * (1.0f - saturate((f.dist - 30.0f) * 0.200000003f));
    return bpl_composite_lit(i, f, s, glow * (fade * w2), sps_dir_light(i, s, camera_pos, bpl_dir_occ(i)));
}
float4 spl3_lm_static_blend3(VSOut i, MaterialPass p) {
    return spl3_lm_static_blend3_glow(i, p, float3(0.0915184021f, 0.701168776f, 0.722672224f));
}

// The three-layer blend of the combat levels (f47fa3612437): spb_blend3_layers_surface, no glow.
float4 spl3_lm_static_layers3_blend(VSOut i, MaterialPass p) {
    const BplFrame f = bpl_frame(i);
    const BplSurface s = spb_blend3_layers_surface(i, p, f);
    return bpl_composite_lit(i, f, s, float3(0.0f, 0.0f, 0.0f), sps_dir_light(i, s, camera_pos, bpl_dir_occ(i)));
}

// The mesh-list template's directional light (ps_57E2EDE896F7CC83_e000_217413668764.ll:3490-4080): no level-table
// branch; k_primary_dir_light reaches the surface when k_primary_dir_light_idx is -1 or names a bit of
// reflectioncb.k_dirlight_mask, which a mesh-list row's LPIDX carries as its dl byte.
float3 spl3_meshlist_dir_light(VSOut i, BplSurface s, float3 eye, float dir_occ) {
    return spl3_primary_dir_light(i, s, eye, dir_occ, rt_dirlight_mask_reaches(i.dlmask, sps_primary_slot()));
}

// The paint surface: spl3_paint_surface (body_layer_surfaces.hlsli).
float4 spl3_lm_meshlist_paint(VSOut i, MaterialPass p) {
    const BplFrame f = bpl_frame(i);
    const BplSurface s = spl3_paint_surface(i, p, f);
    return bpl_composite_lit(i, f, s, float3(0.0f, 0.0f, 0.0f), spl3_meshlist_dir_light(i, s, camera_pos, bpl_dir_occ(i)));
}
