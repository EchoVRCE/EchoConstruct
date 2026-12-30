// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// The combat maps' lightmapped glass (GLASS3 families B and C): 792E's forward template (bpl_fwd_brdf, no lightmap
// diffuse or SG term) lit by a directional light, the clustered lights and the probe, every light of the 0x10 class
// transmitting from behind, with a computed SV_Target1. Included by their modules.
#ifndef SPB_LM_STATIC_GLASS
#define SPB_LM_STATIC_GLASS

struct SpbLmGlass {
    BplFrame   f;
    BplSurface s;
    float3     kd;     // the diffuse colour bpl_fwd_brdf takes
    float3     back;   // what a diffuse light behind the surface adds per unit of -N.L
};

// ps_91F1F9D531755E33_e000_1723e1cd06d8.ll:578-775. Every map at uv: k 0 normal, 1 diffuse (kd = rgb x kd_scale),
// 2 specular (F0 = rgb x a), 3 components (r roughness, b metal), 4 the back transmittance (sat(rgb x back_map_scale)
// x (1 - spec.a) x back_scale).
SpbLmGlass spb_lmg_surface(VSOut i, MaterialPass p, float kd_scale, float back_scale, float back_map_scale) {
    SpbLmGlass g;
    g.f = bpl_frame(i);
    const float4 spec = bp_tex(p, 2u, i.uv);
    const float4 comp = bp_tex(p, 3u, i.uv);
    g.s.n = bpl_mapped_normal(g.f, bp_tex(p, 0u, i.uv).rg);
    g.s.albedo = bp_tex(p, 1u, i.uv).rgb;
    g.s.spec = spec.rgb * spec.a;
    g.s.spec_a = spec.a;
    g.s.rough = comp.x;
    g.s.cavity = 1.0f;
    g.s.metal_keep = saturate(1.0f - comp.z);
    g.kd = g.s.albedo * kd_scale;
    g.back = (1.0f - g.s.spec_a) * back_scale * saturate(bp_tex(p, 4u, i.uv).rgb * back_map_scale);
    return g;
}

float3 spb_lmg_light(SpbLmGlass g, float3 v, float3 l, uint flags) {
    const float ndl = dot(l, g.s.n);
    if (ndl > 0.0f) return saturate(ndl) * bpl_fwd_brdf(g.s, g.kd, v, l, flags);
    if ((flags & RT_DIFFUSE) != 0u) return g.back * -ndl;
    return float3(0.0f, 0.0f, 0.0f);
}

float3 spb_lmg_dir_shade(VSOut i, SpbLmGlass g, RuntimeLight l, float shadow) {
    const float3 eye = camera_pos;
    const float fog = (l.flags & RT_FOG) != 0u ? exp2(bpl_fog_density() * -1.44269502f * length(eye - i.world)) : 1.0f;
    return l.colour * shadow * fog * spb_lmg_light(g, normalize(eye - i.world), l.pos, l.flags);
}

// k_primary_dir_light gated by flag 0x10, the light mask and `reaches`, through its cascades where it casts them.
float3 spb_lmg_primary(VSOut i, SpbLmGlass g, float dir_occ, bool reaches) {
    if (!sps_has_primary()) return float3(0.0f, 0.0f, 0.0f);
    const RuntimeLight l = sps_primary_light();
    if (rt_masked_out(l, RT_LIGHTS_VOLUME, i.lpidx) || !reaches) return float3(0.0f, 0.0f, 0.0f);
    const float shadow = sps_primary_cascaded() ? sps_primary_cascade_shadow(i, dir_occ) : rt_unshadowed_primary(l, dir_occ);
    return spb_lmg_dir_shade(i, g, l, shadow);
}

// Family B (ps_4B342F962C003039_e000_33512f4f1464.ll): sps_dir_light's choice by LPIDX's dl byte. dl >= 0x80: the
// level table's entry dl & 0x7F, DirOcc where its flag 0x80 asks. Else k_primary_dir_light where
// k_primary_dir_light_idx lets it reach the surface.
float3 spb_lmg_dir_light_dl(VSOut i, SpbLmGlass g, float dir_occ) {
    const uint dl = (i.lpidx >> 8) & 0xFFu;
    if ((dl & 0x80u) != 0u) {
        const uint slot = dl & 0x7Fu;
        if (slot >= bpl_level_slots()) return float3(0.0f, 0.0f, 0.0f);
        const RuntimeLight l = bpl_level_light(slot);
        if (rt_masked_out(l, RT_LIGHTS_VOLUME, i.lpidx)) return float3(0.0f, 0.0f, 0.0f);
        return spb_lmg_dir_shade(i, g, l, rt_unshadowed_primary(l, dir_occ));
    }
    return spb_lmg_primary(i, g, dir_occ, rt_primary_reaches(i.lpidx, sps_primary_slot()));
}

// NOT oracle-checked (the oracle's clusters are empty): the clustered lights of the 0x10 class, PunOcc where a
// light's flag 0x40 asks (family C reads none: pun_occ 1).
float3 spb_lmg_punctual(VSOut i, SpbLmGlass g, float pun_occ) {
    const float3 eye = camera_pos;
    float3 sum = float3(0.0f, 0.0f, 0.0f);
    for (uint j = bpl_punctual_begin(); j < bpl_punctual_end(); ++j) {
        const RuntimeLight l = bpl_light(j);
        if (rt_masked_out(l, RT_LIGHTS_VOLUME, i.lpidx)) continue;
        float3 radiance, l_dir;
        const float occ = (l.flags & RT_PUNCTUAL_OCC) != 0u ? pun_occ : 1.0f;
        if (!rt_punctual_radiance(l, i.world, occ, eye, bpl_fog_density(), radiance, l_dir)) continue;
        sum += radiance * spb_lmg_light(g, normalize(eye - i.world), l_dir, l.flags);
    }
    return sum;
}

// :2596-2670. The lights, the probe (spec-occluded), the perframe fog; rgb clamped to [0, 11000], a = 1. k 5 is the
// transmittance of what is behind: SV_Target1 = sat(rgb x behind_scale x (1 - sat(|1 - V.N|^2.936))).
float4 spb_lmg_out(VSOut i, MaterialPass p, SpbLmGlass g, float3 lights, float behind_scale) {
    const float3 r = -g.f.v - 2.0f * dot(-g.f.v, g.s.n) * g.s.n;
    const float3 c = lights + bpl_fwd_probe(i, g.f, g.s, bpl_spec_occlusion(i, g.f, r));
    const float edge = saturate(exp2(log2(abs(1.0f - dot(g.f.v, g.s.n))) * 2.93600011f));
    bp_target1 = saturate(bp_tex(p, 5u, i.uv).rgb * behind_scale * (1.0f - edge));
    return bpl_out(max(bpl_perframe_fog(c, g.f.dist, i.world.y), 0.0f), 1.0f);
}

// Family C: k_primary_dir_light alone (no dl byte, no level table, no k_primary_dir_light_idx), and neither DirOcc
// nor PunOcc is read (ps_91F1F9D531755E33_e000_1723e1cd06d8.ll:1813-2595). k 4 and k 5 are one map in most of it.
float4 spb_lm_static_glass(VSOut i, MaterialPass p, float kd_scale, float back_scale, float back_map_scale,
                           float behind_scale) {
    const SpbLmGlass g = spb_lmg_surface(i, p, kd_scale, back_scale, back_map_scale);
    return spb_lmg_out(i, p, g, spb_lmg_punctual(i, g, 1.0f) + spb_lmg_primary(i, g, 1.0f, true), behind_scale);
}

// Family B: the directional light by LPIDX's dl byte with DirOcc, the clustered lights with PunOcc.
float4 spb_lm_static_glass_dl_b(VSOut i, MaterialPass p, float kd_scale, float back_scale, float back_map_scale,
                                float behind_scale) {
    const SpbLmGlass g = spb_lmg_surface(i, p, kd_scale, back_scale, back_map_scale);
    const float pun_occ = bpl_lm(i, 2u, float(i.lightset), float4(1.0f, 1.0f, 1.0f, 1.0f)).x;
    return spb_lmg_out(i, p, g, spb_lmg_punctual(i, g, pun_occ) + spb_lmg_dir_light_dl(i, g, bpl_dir_occ(i)), behind_scale);
}
float4 spb_lm_static_glass_dl(VSOut i, MaterialPass p, float kd_scale, float back_scale, float behind_scale) {
    return spb_lm_static_glass_dl_b(i, p, kd_scale, back_scale, 1.0f, behind_scale);
}

#endif
