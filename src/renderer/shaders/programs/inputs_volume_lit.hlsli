// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// The irradiance-volume programs' shared terms: the clustered decals and the volume's diffuse lobes and three-lobe SH
// specular (ps_7521A42FC7447719_e000_ed2bce7138c6.ll, cited bare below), and the volume-lit dynamic composite
// template (ps_0AD9C79844AB515D_e000_7f389fbc0f59.ll, cited "7f38"). The engine inputs are inputs_volume.hlsli's
// accessors, and the dynamic composite template's own below (the oracle's model=volume serves them under BP_ORACLE),
// whose harness defines BP_ORACLE_VOLUME (other models' harnesses lack these accessors).
#if !defined(BP_ORACLE) || defined(BP_ORACLE_VOLUME)

#ifndef BP_ORACLE
// LIGHTUV for a draw without a lightmap page: the preview's dynamic VSOut carries LIGHTSET -1, the engine's dynamic VS
// no lightmap texcoord at all [I: LIGHTUV 0], so AO0/AO1 read their defaults (diffuse occlusion 1).
float3 spv_lightuv(VSOut i) { return i.lightset < 0 ? float3(0.0f, 0.0f, 0.0f) : float3(i.lightuv, float(i.lightset)); }
// (dirshadow, lightshadow): gTex3DFloatTable[k_dirlight_shadow_volume_idx / k_light_shadow_volume_idx] at the
// irradiance uvw, from the preview's shadow atlas (volume_term.hlsli). Without a volume: the engine's "Default 3D
// Shadow Texture", one R16_UNORM texel 0xFFFF, so 1: unshadowed (BK13B.md).
float2 spv_volume_shadows(VSOut i, float3 uvw) {
    if (i.volume >= volume_count) return float2(1.0f, 1.0f);
    const uint row = i.volume * VOLUME_ROWS;
    const float4 box = volume_rows[row + 4u];
    uint w, h, d;
    volume_shadow_atlas.GetDimensions(w, h, d);
    const float3 texel = saturate(uvw) * box.yzw + float3(1.0f, 1.0f, box.x);
    return volume_shadow_atlas.SampleLevel(lightmap_sampler, texel / float3(w, h, d), 0);
}
// irradiancecb.k_irradiance_volume_idx: the preview's volume index (-1 without one).
uint spv_irradiance_volume_idx(VSOut i) { return i.volume < volume_count ? i.volume : 0xFFFFFFFFu; }
// perframecb.k_irrvol_dlshadow_bake_flags (@4336). The preview binds none: every volume's directional shadow reads
// as not baked, so the light takes its cascades where it casts them, as the generic volume-lit path does.
uint2 spv_dlshadow_bake_flags() { return uint2(0u, 0u); }
// k_irradiance_dir_lights[k_irradiance_volume_idx], or k_primary_dir_light where the index is -1. The preview has
// the primary only and takes it for every volume (scene.hlsl's volume-lit path, INFERRED in BK14.md).
bool spv_dir_light(VSOut i, out RuntimeLight l) {
    l = runtime_lights[0];
    return rt_primary_count != 0u;
}
// The light's shadow strength (direction_shadowstrength.y's high half) > 0: the preview draws cascades exactly then.
bool spv_dir_casts_cascades(VSOut i) { return csm_count != 0u; }
float spv_dir_cascade_shadow(VSOut i, float dirshadow) { return csm_primary_shadow(i.world, dirshadow); }
#endif

#include "body_decal.hlsli"

// One channel of the volume's diffuse lobe, before 1/pi: t0 the DC, v = t0 (2 (t3, t1, t2) - 1). :1129-1239
float spv_volume_lobe_unscaled(float t0, float3 v, float3 n) {
    if (!(t0 > 0.0f)) return 0.0f;
    const float len = sqrt(dot(v, v));
    const float ndl = (dot(v / len, n) + 1.0f) * 0.5f;
    const float r = len / t0;
    const float q = (1.0f - r) / (1.0f + r);
    return t0 * ((1.0f - q) * (r * 2.0f + 2.0f) * exp2(log2(abs(ndl)) * (r * 2.0f + 1.0f)) + q);
}

// The four k_irradiance taps at the OBB's unit position: t0 the DC, (vx, vy, vz) = 2 t0 (2 (t3, t1, t2) - 1).
// :1047-1126, 7f38 :1116-1197
struct SpvVolume {
    float3 uvw;
    float3 t0, vx, vy, vz;
};

SpvVolume spv_volume(VSOut i) {
    SpvVolume v;
    const float4x4 to_unit = spv_volume_transform(i);
    const float3 p3 = i.world;
    v.uvw = (p3.x * to_unit[0].xyz + p3.y * to_unit[1].xyz + p3.z * to_unit[2].xyz + to_unit[3].xyz) * 0.5f + 0.5f;
    v.t0 = spv_volume_tex(i, 0u, v.uvw).rgb;
    const float3 dc = v.t0 * 2.0f;
    v.vy = dc * (spv_volume_tex(i, 1u, v.uvw).rgb * 2.0f - 1.0f);
    v.vz = dc * (spv_volume_tex(i, 2u, v.uvw).rgb * 2.0f - 1.0f);
    v.vx = dc * (spv_volume_tex(i, 3u, v.uvw).rgb * 2.0f - 1.0f);
    return v;
}

// The diffuse lobe per channel at normal n, before 1/pi.
float3 spv_volume_diffuse(SpvVolume v, float3 n) {
    return float3(spv_volume_lobe_unscaled(v.t0.r, float3(v.vx.r, v.vy.r, v.vz.r) * 0.5f, n),
                  spv_volume_lobe_unscaled(v.t0.g, float3(v.vx.g, v.vy.g, v.vz.g) * 0.5f, n),
                  spv_volume_lobe_unscaled(v.t0.b, float3(v.vx.b, v.vy.b, v.vz.b) * 0.5f, n));
}

// The three fixed lobes (x, y, z) the specular evaluates the volume along, bent onto the caller's frame.
static const float3 kSpvLobeDirs[3] = { float3(-0.408248276f, -0.707106769f, 0.577350259f),
                                        float3(-0.408248276f, 0.707106769f, 0.577350259f),
                                        float3(0.816496611f, 0.0f, 0.577350259f) };

// The volume's SH radiance along each lobe `l`, through GGX at roughness `rough` (>= 0.001) and Fresnel `f0`,
// times `gate`. :1240-1383, 7f38 :1326-1482
float3 spv_volume_spec(SpvVolume vol, float3 l[3], float3 n, float3 v, float3 f0, float gate, float rough) {
    const float r2 = rough * rough;
    const float a2 = r2 * r2;
    const float k = (r2 * 0.5f + 0.5f) * (r2 * 0.5f + 0.5f);
    const float ndv = saturate(dot(n, v));
    const float gv = 1.0f / (sqrt(ndv * ndv * (1.0f - k) + k) + ndv);
    float3 spec = float3(0.0f, 0.0f, 0.0f);
    [unroll] for (uint d = 0u; d < 3u; ++d) {
        const float3 c1 = l[d] * 0.488602519f;
        const float3 radiance = max(c1.x * vol.vx + vol.t0 * 0.282094806f + c1.y * vol.vy + c1.z * vol.vz, 0.0f) * 3.14159274f;
        const float ndl = dot(l[d], n);
        if (!(ndl > 0.0f)) continue;
        const float3 h = normalize(v + l[d]);
        const float3 f = bpl_pow5(saturate(dot(l[d], h))) * (1.0f - f0) + f0;
        const float ndh = saturate(dot(n, h));
        const float t = ndh * ndh * (a2 - 1.0f) + 1.0f;
        const float dist = a2 / (t * t * 3.14159274f);
        const float sl = saturate(ndl);
        const float gl = 1.0f / (sqrt(sl * sl * (1.0f - k) + k) + sl);
        spec += radiance * (gate * f * sl * (gl * dist * gv));
    }
    return spec;
}

// 7f38 :2544-3345. The volume's directional light, k_irradiance_dir_lights[k_irradiance_volume_idx] (k_primary_dir_light
// where the index is -1), gated by flag 0x8 and the light mask. Its cascades, with dirshadow beyond them, where it casts
// them and flag 0x100 asks or k_irrvol_dlshadow_bake_flags has no bit for the volume (bit idx & 31 of .x, and of .y
// past 31); else dirshadow where flag 0x80 asks.
float3 spv_volume_dir_light(VSOut i, BplSurface s, float dirshadow, float2 ssao) {
    RuntimeLight l;
    if (!spv_dir_light(i, l)) return float3(0.0f, 0.0f, 0.0f);
    if ((l.flags & RT_LIGHTS_STATIC) == 0u || ((l.flags >> 16) & spv_light_mask(i)) == 0u) return float3(0.0f, 0.0f, 0.0f);
    const uint idx = spv_irradiance_volume_idx(i);
    const uint bit = 1u << (idx & 31u);
    const uint2 baked = spv_dlshadow_bake_flags();
    const bool unbaked = ((baked.x & bit) | (baked.y & (idx > 31u ? bit : 0u))) == 0u;
    const bool cascades = ((l.flags & 0x100u) != 0u || unbaked) && spv_dir_casts_cascades(i);
    const float shadow = cascades ? spv_dir_cascade_shadow(i, dirshadow) : rt_unshadowed_primary(l, dirshadow);
    return bpl_dir_light_shade_ao(i, s, camera_pos, l, shadow, cascades ? float2(1.0f, 1.0f) : ssao);   // swatch :3966-3967
}
float3 spv_volume_dir_light(VSOut i, BplSurface s, float dirshadow) {
    return spv_volume_dir_light(i, s, dirshadow, float2(1.0f, 1.0f));
}

// 7f38 :1050-3495. A composite surface on a volume-lit dynamic mesh. AO0's DC times the cavity occludes the volume's
// diffuse and the AO0/AO1 ray occlusion the probe; the volume's SH specular (lobes on the vertex frame) takes the SG
// share of the specular and the probe the rest; then the clustered lights (lightshadow), the volume's directional
// light (dirshadow) and the perframe fog. rgb FMax 0, a = 1. `ssao` is the swatch template's SSAO prepass occlusion
// (diffuse, specular), (1, 1) elsewhere: it gates the volume and probe specular and the directional light off its
// cascades. The swatch's clustered lights also take it (points: x / y; spots: lerped to 1 by their shadow strength,
// which RuntimeLight does not carry), NOT applied here; with k_enable_prepass 0, as in the preview, it is 1.
// `fog` false: 24993970921a's permutation ends before the perframe fog.
float4 spv_volume_composite_lit_ao_f(VSOut i, BplFrame f, BplSurface s, float3 emissive, float2 ssao, bool fog) {
    const float4 sg = bpl_sgopts();
    const float rough = max(s.rough, 0.00100000005f);
    const float3 r = -f.v - 2.0f * dot(-f.v, s.n) * s.n;
    float a0;
    const float occ = bpl_spec_occlusion_at(f, r, spv_lightuv(i), a0);   // :1050-1092
    const float cutoff = saturate(sg.x - sg.y);
    const float w_spec = (rough < sg.x && rough > cutoff) ? 1.0f - (sg.x - rough) / sg.y : (rough > cutoff ? 1.0f : 0.0f);

    const SpvVolume vol = spv_volume(i);
    const float2 shadows = spv_volume_shadows(i, vol.uvw);   // :1198-1201
    float3 l[3];
    [unroll] for (uint d = 0u; d < 3u; ++d)
        l[d] = mad(kSpvLobeDirs[d].z, f.n0, mad(kSpvLobeDirs[d].y, f.b, kSpvLobeDirs[d].x * f.t));
    const float3 to_eye = camera_pos - i.world;
    const float3 v = to_eye * rsqrt(dot(to_eye, to_eye));
    const float spec_gate = saturate(dot(s.spec, float3(333.0f, 333.0f, 333.0f))) * ssao.y;
    const float3 spec = spv_volume_spec(vol, l, s.n, v, s.spec, spec_gate, rough) * w_spec;

    const float3 probe = bpl_probe(i, f, s, occ * ssao.y, w_spec);                     // :1491-1719
    const float3 lights = bpl_punctual_lights(i, s, camera_pos, shadows.y);   // :1720-2543, NOT oracle-checked
    const float3 dir = spv_volume_dir_light(i, s, shadows.x, ssao);
    const float3 diffuse = s.albedo * 0.318309873f * (1.0f - s.spec_a) * s.metal_keep * (saturate(a0) * s.cavity) *
                           spv_volume_diffuse(vol, s.n) * spv_world_ambient_irradiance();   // :3350-3368
    const float3 c = bp_emissive(emissive) + probe + lights + dir + (diffuse + spec) * spv_ggx_irradiance_intensity();
    return float4(max(fog ? bpl_perframe_fog(c, f.dist, i.world.y) : c, 0.0f), 1.0f);
}
float4 spv_volume_composite_lit_ao(VSOut i, BplFrame f, BplSurface s, float3 emissive, float2 ssao) {
    return spv_volume_composite_lit_ao_f(i, f, s, emissive, ssao, true);
}
float4 spv_volume_composite_lit(VSOut i, BplFrame f, BplSurface s, float3 emissive) {
    return spv_volume_composite_lit_ao(i, f, s, emissive, float2(1.0f, 1.0f));
}

// 7f38 :709-1050 (5b7da3faf24e the same on its own slots). The weapon composite under three painted layers. Layer 1,
// m = sat(BLEND.x) sat(mask.r), takes albedo to its tint, F0 to 0.00986 + 0.97614 tint, specular.a to 0.986 and
// metal_keep to 1, and trades 0.1 m of the layer-0 emissive (action map x tint x intensity) for the sight bead
// (6.6993, 30, 1.2896). Layers 2 and 3 (sat(BLEND.y) sat(scale overheat.r), sat(BLEND.z) sat(scale fire.r)) add their
// emissive tint x intensity and raise metal_keep, unclamped. Tints are sRGB (pow 2.2). k 0 = diffuse, 1 = specular,
// 2 = components, 3 = normals, 4 = metal/tint/blend mask, 5 = sight bead, 6 = overheat, 7 = fire, 8 = action.
float4 spv_weapon_2t(VSOut i, MaterialPass p) {
    const BplFrame f = bpl_frame(i);
    BplSurface s = bpl_composite_surface(i, p, bpl_mapped_normal(f, bp_tex(p, 3u, i.uv).rg));
    const float3 tint1 = bpl_pow22(float3(bp_matparam(p, 0u), bp_matparam(p, 4u), bp_matparam(p, 8u)));
    const float3 tint0 = bpl_pow22(float3(bp_matparam(p, 80u), bp_matparam(p, 84u), bp_matparam(p, 88u)));
    const float3 e2 = bpl_pow22(float3(bp_matparam(p, 48u), bp_matparam(p, 52u), bp_matparam(p, 56u))) * bp_matparam(p, 24u);
    const float3 e3 = bpl_pow22(float3(bp_matparam(p, 32u), bp_matparam(p, 36u), bp_matparam(p, 40u))) * bp_matparam(p, 20u);

    const float m = saturate(i.blend.x) * saturate(bp_tex(p, 4u, i.uv).r);
    const float3 coat_spec = (0.00985999964f - tint1 * 0.00985999964f) + tint1 * 0.986000001f;
    s.albedo = (1.0f - m) * s.albedo + m * tint1;
    s.metal_keep = (1.0f - m) * s.metal_keep + m;
    s.spec = s.spec * (1.0f - m) + m * coat_spec;
    s.spec_a = (1.0f - m) * s.spec_a + m * 0.986000001f;
    const float bead = m * 0.100000001f;
    float3 emissive = bp_matparam(p, 64u) * bp_tex(p, 8u, i.uv).rgb * tint0 * (1.0f - bead) +
                      bp_tex(p, 5u, i.uv).rgb * float3(6.69930267f, 30.0f, 1.28961396f) * bead;

    const float w2 = saturate(i.blend.y) * saturate(bp_matparam(p, 28u) * bp_tex(p, 6u, i.uv).r);
    const float w3 = saturate(i.blend.z) * saturate(bp_matparam(p, 16u) * bp_tex(p, 7u, i.uv).r);
    s.metal_keep = s.metal_keep + w2 + w3;
    emissive = emissive + e2 * w2 + e3 * w3;
    return spv_volume_composite_lit(i, f, s, emissive);
}

// ps_DCCD61129E77840D_e000_02a793dfb862.ll:774-1152. The composite surface (normal map on the vertex frame) with
// `emissive`, under the clustered decals (spv_decals: they move the normal, emissive, albedo, F0, specular.a,
// roughness and the cavity, which takes the place of their AO; metal_keep stays the map's), lit by
// spv_volume_composite_lit (:1152-4209).
float4 spv_decal_composite_lit_n(VSOut i, MaterialPass p, BplFrame f, float3 n, float3 emissive) {
    BplSurface b = bpl_composite_surface(i, p, n);
    SpvSurface s;
    s.n = b.n;
    s.emissive = emissive;
    s.ao = b.cavity;
    s.rough = b.rough;
    s.spec_level = b.spec_a;
    s.f0 = b.spec;
    s.albedo = b.albedo;
    s = spv_decals(i, s, f.n0);
    b.n = s.n;
    b.albedo = s.albedo;
    b.spec = s.f0;
    b.spec_a = s.spec_level;
    b.rough = s.rough;
    b.cavity = s.ao;
    return spv_volume_composite_lit(i, f, b, s.emissive);
}

float4 spv_decal_composite_lit(VSOut i, MaterialPass p, float3 emissive) {
    const BplFrame f = bpl_frame(i);
    return spv_decal_composite_lit_n(i, p, f, bpl_mapped_normal(f, bp_tex(p, 3u, i.uv).rg), emissive);
}

// 095cd9cdc9c9: the normal map at `normal_strength` (bpl_mapped_normal_k).
float4 spv_decal_composite_lit_k(VSOut i, MaterialPass p, float3 emissive, float normal_strength) {
    const BplFrame f = bpl_frame(i);
    return spv_decal_composite_lit_n(i, p, f, bpl_mapped_normal_k(f, bp_tex(p, 3u, i.uv).rg, normal_strength), emissive);
}

// ps_34AEE7965F5517EF_e000_71178bbd4d31.ll:794-1800 (7a4537aba7's four PSs differ in their literals, :838-855 and
// :950-952, and the slots). A colour swatch under the clustered decals: c = colour map x vertex COLOR, albedo
// `albedo_scale` c, F0 (s - s c) `spec_mix` + s c with s = specular map x `spec_scale`, specular.a `spec_a`, roughness
// `rough`, `emissive` (0 in 7a4537aba7's), the SSAO prepass's diffuse occlusion as the decals' AO; metal_keep 1, the
// prepass occlusion taking its place in the probe. Lit by spv_volume_composite_lit_ao with that occlusion. k 0 = colour,
// 1 = specular, 2 = normals. 24993970921a scales the albedo per channel and takes no fog.
float4 spv_swatch_decal_lit_f(VSOut i, MaterialPass p, float3 spec_scale, float spec_mix, float3 albedo_scale, float rough,
                              float spec_a, float3 emissive, bool fog) {
    const BplFrame f = bpl_frame(i);
    const float3 n = bpl_mapped_normal(f, bp_tex(p, 2u, i.uv).rg);
    const float3 c = bp_tex(p, 0u, i.uv).rgb * i.vtxcol;
    const float3 sm = bp_tex(p, 1u, i.uv).rgb * spec_scale;
    const float2 ssao = spv_ssao(i);   // :856-871
    SpvSurface s;
    s.n = n;
    s.emissive = emissive;
    s.ao = ssao.x;
    s.rough = rough;
    s.spec_level = spec_a;
    s.f0 = (sm - sm * c) * spec_mix + sm * c;
    s.albedo = c * albedo_scale;
    s = spv_decals(i, s, f.n0);
    BplSurface b;
    b.albedo = s.albedo;
    b.spec = s.f0;
    b.spec_a = s.spec_level;
    b.rough = s.rough;
    b.cavity = s.ao;
    b.metal_keep = 1.0f;
    b.n = s.n;
    return spv_volume_composite_lit_ao_f(i, f, b, s.emissive, ssao, fog);
}
float4 spv_swatch_decal_lit_e(VSOut i, MaterialPass p, float3 spec_scale, float spec_mix, float albedo_scale, float rough,
                              float spec_a, float3 emissive) {
    return spv_swatch_decal_lit_f(i, p, spec_scale, spec_mix, albedo_scale.xxx, rough, spec_a, emissive, true);
}
float4 spv_swatch_decal_lit(VSOut i, MaterialPass p, float3 spec_scale, float spec_mix, float albedo_scale, float rough,
                            float spec_a) {
    return spv_swatch_decal_lit_e(i, p, spec_scale, spec_mix, albedo_scale, rough, spec_a, float3(0.0f, 0.0f, 0.0f));
}
#endif
