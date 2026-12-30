// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// The volume-lit composite programs (G-LIT-[DECAL-]LM-VOL-REFL[-MP]-*T, dynamic meshes): the static composite
// template's surface, probe and lights on the irradiance volume instead of the lightmap. The scene's accessors read
// scene.hlsl's resources; the oracle's model (recon/scene_backdrop/oracle/oracle_model_dynlit3.py) defines the same
// functions under BP_ORACLE. The file sorts after inputs_static / inputs_volume, whose accessors it calls; the
// skeleton compiles only where the spd3_ accessors exist (another model's oracle harness has none).

#ifndef BP_ORACLE
#define SPD3_ACCESSORS 1
// LIGHTUV as the dynamic VS writes it: (TEXCOORD4, reflectioncb.k_lightmap_index). A mesh-list row carries its own;
// the preview gives a dynamic mesh none [I: cb5's writer is not traced], read as (0, 0, 0): the AO pair is skipped
// and occludes nothing.
float3 spd3_lightuv(VSOut i) { return i.lightset < 0 ? float3(0.0f, 0.0f, 0.0f) : float3(i.lightuv, float(i.lightset)); }
// k_ambient_lightmap_ao0 / ao1 (k = 0, 1) at LIGHTUV. An AO map the level leaves unbound reads a0 = 1 with no
// directional term, as bpl_spec_occlusion's unbound 1.
float4 spd3_ao(VSOut i, uint k, float3 uvw) {
    const float4 unbound = k == 0u ? float4(1.0f, 0.5f, 0.0f, 0.0f) : float4(0.5f, 0.5f, 0.0f, 0.0f);
    return bpl_lm(i, 3u + k, uvw.z, unbound);
}
// (dirshadow, lightshadow): k_dirlight_shadow_volume / k_light_shadow_volume .r at the irradiance uvw. Without a
// volume [I] both read 1.
float2 spd3_volume_shadows(VSOut i, float3 uvw) {
    return i.volume < volume_count ? volume_shadows(i.volume, i.world) : float2(1.0f, 1.0f);
}
// reflectioncb.k_light_mask: LPIDX's high half. A dynamic CModel's cb5 is the constant {0, 1, 0, ~0} its scene
// constructor writes, which the VS gives every dynamic draw as DYNAMIC_LPIDX.
uint spd3_light_mask(VSOut i) { return i.lpidx >> 16; }
// irradiancecb.k_irradiance_volume_idx: -1 = perframecb k_primary_dir_light, else k_irradiance_dir_lights[idx].
// Its writer is not traced (BK14.md): the preview has the primary light only.
uint spd3_irradiance_volume_idx() { return 0xFFFFFFFFu; }
RuntimeLight spd3_irradiance_dir_light(uint idx) { return runtime_lights[0]; }
bool spd3_irradiance_light_cascaded(uint idx) { return false; }
// perframecb k_irrvol_dlshadow_bake_flags (@4336): writer not traced (BK14.md); every bit clear, so a shadowed
// directional light takes the cascades.
uint2 spd3_dlshadow_bake_flags() { return uint2(0u, 0u); }
#endif

#ifdef SPD3_ACCESSORS
// ps_CB36757D9DE7EB1D_e000_80c822dae49e.ll:3347-3419 and the cascade / unshadowed paths after it: the light
// k_irradiance_volume_idx names, gated by `gate` and the light mask; the cascades where flag 0x100 is set or the
// light's bake bit is clear, and its shadow strength is above 0 (dirshadow standing where the static path has
// DirOcc), else dirshadow where flag 0x80 asks.
// `ao` scales the diffuse (x) and the specular (y), as bpl_light_brdf_ao's; so does `ssao` where the cascades are off
// (fc16a680064a.ll:4491-4492, select(cascades, 1, ssao)).
float3 spd3_dir_light_ao(VSOut i, BplSurface s, float dirshadow, uint gate, uint light_mask, float2 ao, float2 ssao) {
    const uint idx = spd3_irradiance_volume_idx();
    const uint bit = 1u << (idx & 31u);
    const uint2 baked = spd3_dlshadow_bake_flags();
    const bool unbaked = ((baked.x & bit) | (baked.y & (idx > 31u ? bit : 0u))) == 0u;
    RuntimeLight l;
    bool shadowed;
    if (idx == 0xFFFFFFFFu) {
        if (!sps_has_primary()) return float3(0.0f, 0.0f, 0.0f);
        l = sps_primary_light();
        shadowed = sps_primary_cascaded();
    } else {
        l = spd3_irradiance_dir_light(idx);
        shadowed = spd3_irradiance_light_cascaded(idx);
    }
    if (rt_masked_out(l, gate, light_mask << 16)) return float3(0.0f, 0.0f, 0.0f);
    const bool cascades = ((l.flags & 0x100u) != 0u || unbaked) && shadowed;
    const float shadow = cascades ? sps_primary_cascade_shadow(i, dirshadow) : rt_unshadowed_primary(l, dirshadow);
    return bpl_dir_light_shade_ao(i, s, camera_pos, l, shadow, cascades ? ao : ao * ssao);
}
float3 spd3_dir_light(VSOut i, BplSurface s, float dirshadow, uint gate, uint light_mask) {
    return spd3_dir_light_ao(i, s, dirshadow, gate, light_mask, float2(1.0f, 1.0f), float2(1.0f, 1.0f));
}

// :2540-3345, NOT oracle-checked (the oracle's clusters are empty): bpl_punctual_lights with the draw's light mask
// and lightshadow where the static path has PunOcc.
float3 spd3_punctual_lights_ao(VSOut i, BplSurface s, float lightshadow, uint gate, uint light_mask, float2 ao) {
    float3 sum = float3(0.0f, 0.0f, 0.0f);
    const uint mask = light_mask << 16;
    for (uint j = bpl_punctual_begin(); j < bpl_punctual_end(); ++j) {
        const RuntimeLight l = bpl_light(j);
        if (rt_masked_out(l, gate, mask)) continue;
        float3 radiance, l_dir;
        const float occ = (l.flags & RT_PUNCTUAL_OCC) != 0u ? lightshadow : 1.0f;
        if (!rt_punctual_radiance(l, i.world, occ, camera_pos, bpl_fog_density(), radiance, l_dir)) continue;
        const float ndl = dot(l_dir, s.n);
        if (ndl > 0.0f) sum += radiance * (saturate(ndl) * bpl_light_brdf_ao(s, normalize(camera_pos - i.world), l_dir, l.flags, ao));
    }
    return sum;
}
float3 spd3_punctual_lights(VSOut i, BplSurface s, float lightshadow, uint gate, uint light_mask) {
    return spd3_punctual_lights_ao(i, s, lightshadow, gate, light_mask, float2(1.0f, 1.0f));
}

// The volume-lit composite's SV_Target0 for a surface (80c822dae49e.ll:1846-4246): the AO pair at LIGHTUV, the
// volume's diffuse and its specular along three lobes of the vertex frame, the probe specular, the clustered lights
// with lightshadow, the directional light with dirshadow, then the perframe fog. `emissive` is the decal clusters'
// (0 without them). `gate` is the light flag the PS tests: 0x8, or 0x10 in body a8163d9caa. rgb FMax 0.
// spd3_volume_radiance_with: `light_mask` is reflectioncb.k_light_mask for a dynamic, LPIDX >> 16 for a static;
// `ao_diffuse` false drops AO0 from the volume diffuse, as the static template (e5687acffd) does.
float3 spd3_volume_radiance_with(VSOut i, BplFrame f, BplSurface s, float3 emissive, uint gate, uint light_mask,
                                 bool ao_diffuse) {
    const float4 sg = bpl_sgopts();
    const float rough = max(s.rough, 0.00100000005f);
    const float r2 = rough * rough;
    const float3 r = -f.v - 2.0f * dot(-f.v, s.n) * s.n;

    // :1846-1895
    const float3 luv = spd3_lightuv(i);
    float a0 = 2.50662827f, a0y = 0.0f, a1x = 0.0f, a1y = 0.0f;
    if (any(luv != 0.0f)) {
        const float2 ao0 = spd3_ao(i, 0u, luv).xy;
        const float2 ao1 = spd3_ao(i, 1u, luv).xy;
        a0 = ao0.x * 2.50662827f;
        a0y = ao0.y * 2.89440489f - 1.44720244f;
        a1x = ao1.x * 2.89440489f - 1.44720244f;
        a1y = ao1.y * 2.89440489f - 1.44720244f;
    }
    const float base = a0 * 0.398942292f;
    const float3 r_ts = float3(dot(r, f.t), dot(r, f.b), dot(r, f.n0));
    const float occ = saturate(((-(r_ts.x * a1y) - r_ts.y * a0y) + (r_ts.z * 2.0f - 1.0f) * a1x) * 0.690988302f + base);
    const float ao = (ao_diffuse ? saturate(base) : 1.0f) * s.cavity;

    // :1896-1918
    const float cutoff = saturate(sg.x - sg.y);
    const float sg_weight = (rough < sg.x && rough > cutoff) ? 1.0f - (sg.x - rough) / sg.y : (rough > cutoff ? 1.0f : 0.0f);

    // :1919-2126, the four k_irradiance taps and the shadow volumes at the OBB's unit position.
    const float4x4 to_unit = spv_volume_transform(i);
    const float3 p3 = i.world;
    const float3 uvw = (p3.x * to_unit[0].xyz + p3.y * to_unit[1].xyz + p3.z * to_unit[2].xyz + to_unit[3].xyz) * 0.5f + 0.5f;
    const float3 t0 = spv_volume_tex(i, 0u, uvw).rgb;
    const float3 dc = t0 * 2.0f;
    const float3 vy = dc * (spv_volume_tex(i, 1u, uvw).rgb * 2.0f - 1.0f);
    const float3 vz = dc * (spv_volume_tex(i, 2u, uvw).rgb * 2.0f - 1.0f);
    const float3 vx = dc * (spv_volume_tex(i, 3u, uvw).rgb * 2.0f - 1.0f);
    const float2 shadows = spd3_volume_shadows(i, uvw);
    const float3 e = float3(spv_volume_lobe(t0.r, float3(vx.r, vy.r, vz.r) * 0.5f, s.n),
                            spv_volume_lobe(t0.g, float3(vx.g, vy.g, vz.g) * 0.5f, s.n),
                            spv_volume_lobe(t0.b, float3(vx.b, vy.b, vz.b) * 0.5f, s.n));

    // :2127-2288, the volume's SH along three lobes of the (T, B, N) frame, each through GGX.
    const float3 dirs[3] = { float3(-0.408248276f, -0.707106769f, 0.577350259f),
                             float3(-0.408248276f, 0.707106769f, 0.577350259f),
                             float3(0.816496611f, 0.0f, 0.577350259f) };
    const float a2 = r2 * r2;
    const float k = (r2 * 0.5f + 0.5f) * (r2 * 0.5f + 0.5f);
    const float3 to_eye = camera_pos - i.world;
    const float3 v = to_eye * rsqrt(dot(to_eye, to_eye));
    const float ndv = saturate(dot(s.n, v));
    const float gv = 1.0f / (sqrt(ndv * ndv * (1.0f - k) + k) + ndv);
    const float spec_gate = saturate(dot(s.spec, float3(333.0f, 333.0f, 333.0f)));
    float3 vol_spec = float3(0.0f, 0.0f, 0.0f);
    [unroll] for (uint d = 0u; d < 3u; ++d) {
        // the stock's FMad order: the lobe's GGX spike at low roughness magnifies a 1-ulp difference in l
        const float3 l = mad(dirs[d].z, f.n0, mad(dirs[d].y, f.b, dirs[d].x * f.t));
        const float3 c1 = l * 0.488602519f;
        const float3 radiance = max(c1.x * vx + t0 * 0.282094806f + c1.y * vy + c1.z * vz, 0.0f) * 3.14159274f;
        const float ndl = dot(l, s.n);
        if (!(ndl > 0.0f)) continue;
        const float3 h = normalize(v + l);
        const float3 fr = bpl_pow5(saturate(dot(l, h))) * (1.0f - s.spec) + s.spec;
        const float ndh = saturate(dot(s.n, h));
        const float t = ndh * ndh * (a2 - 1.0f) + 1.0f;
        const float dist = a2 / (t * t * 3.14159274f);
        const float sl = saturate(ndl);
        const float gl = 1.0f / (sqrt(sl * sl * (1.0f - k) + k) + sl);
        vol_spec += radiance * (fr * spec_gate * sl * (gl * dist * gv));
    }

    // :2289-2520, the reflection probe k_probe_index (bpl_composite_lit's).
    float3 probe = float3(0.0f, 0.0f, 0.0f);
    if (sg_weight < 1.0f && i.probe < bpl_probe_count()) {
        const float q = sqrt(saturate(s.rough * s.rough - 0.00999999978f));
        const float3 dir = probe_box_direction(bpl_probe_box(i.probe), i.world, r);
        const float3 cube = bpl_probe_sample(i.probe, dir, q * 8.0f);
        const float3 fp = saturate(bpl_pow5(saturate(dot(s.n, f.v))) * (1.0f - s.spec) / ((saturate(q) + 0.00100000005f) * 2.0f + 1.0f) + s.spec);
        probe = occ * s.metal_keep * (1.0f - sg_weight) * cube * fp * spec_gate * bpl_world_ambient_spec();
    }

    const float3 lights = spd3_punctual_lights(i, s, shadows.y, gate, light_mask) +
                          spd3_dir_light(i, s, shadows.x, gate, light_mask);
    // :4152-4181
    const float3 diffuse = s.metal_keep * (1.0f - s.spec_a) * s.albedo * ao * e * spv_world_ambient_irradiance();
    const float3 c = probe + bp_emissive(emissive) + lights + (diffuse + vol_spec * sg_weight) * spv_ggx_irradiance_intensity();
    return max(bpl_perframe_fog(c, f.dist, i.world.y), 0.0f);
}

float3 spd3_volume_radiance(VSOut i, BplFrame f, BplSurface s, float3 emissive, uint gate) {
    return spd3_volume_radiance_with(i, f, s, emissive, gate, spd3_light_mask(i), true);
}

// The template by the draw's instance kind, the one structural switch between a static-instance body and its dynamic
// permutation (ps_CE9D79F3798E5095_e000_2f845b1f7501.ll vs ps_E325624CF6336D05_e000_7a3f19ac59e9.ll): a dynamic
// instance reads reflectioncb's probe and light mask (:760-762, the mask & 0xFFFF at :1160) and AO0 occludes the
// volume diffuse (:1970, :2368); a static one reads LPIDX's (7a3f's :747-748) and does not.
float3 spd3_volume_radiance_instance(VSOut i, BplFrame f, BplSurface s, float3 emissive, bool dynamic_instance) {
    const uint light_mask = dynamic_instance ? spd3_light_mask(i) : i.lpidx >> 16;
    return spd3_volume_radiance_with(i, f, s, emissive, RT_LIGHTS_STATIC, light_mask, dynamic_instance);
}

float4 spd3_volume_lit(VSOut i, BplFrame f, BplSurface s, float3 emissive) {
    return float4(spd3_volume_radiance(i, f, s, emissive, RT_LIGHTS_STATIC), 1.0f);
}

// 80c822dae49e's surface: the composite maps and the wave detail normal at uv / 2 (sps_lm_static_detail's). k 0 =
// composite_diffuse, 1 = composite_specular, 2 = composite_components, 3 = composite_normals, 4 = the detail normal.
float4 spd3_composite_detail(VSOut i, MaterialPass p) {
    const BplFrame f = bpl_frame(i);
    const float3 n = bpl_detail_normal(f, bp_tex(p, 3u, i.uv).rg, bp_tex(p, 4u, i.uv * 0.5f).rg);
    return spd3_volume_lit(i, f, bpl_composite_surface(i, p, n), float3(0.0f, 0.0f, 0.0f));
}
// spd3_composite_detail's surface less `albedo_k` x a detail albedo map (k 5) sampled at the detail normal's uv / 2.
float4 spd3_composite_detail_albedo(VSOut i, MaterialPass p, float albedo_k) {
    const BplFrame f = bpl_frame(i);
    const float2 detail_uv = i.uv * 0.5f;
    const float3 n = bpl_detail_normal(f, bp_tex(p, 3u, i.uv).rg, bp_tex(p, 4u, detail_uv).rg);
    BplSurface s = bpl_composite_surface(i, p, n);
    s.albedo = s.albedo - bp_tex(p, 5u, detail_uv).rgb * albedo_k;
    return spd3_volume_lit(i, f, s, float3(0.0f, 0.0f, 0.0f));
}
// The same surface with the detail map at uv * `detail_uv` and of strength `strength` (0.5 and 0.05 above).
float4 spd3_composite_detail_k(VSOut i, MaterialPass p, float detail_uv, float strength) {
    const BplFrame f = bpl_frame(i);
    const float3 n = bpl_detail_normal_k(f, bp_tex(p, 3u, i.uv).rg, bp_tex(p, 4u, i.uv * detail_uv).rg, strength);
    return spd3_volume_lit(i, f, bpl_composite_surface(i, p, n), float3(0.0f, 0.0f, 0.0f));
}

// The cutout permutation (ps_145FB5E167B7B473_e000_604810865d1b.ll): the composite maps at (u x `u_scale`, v) and
// the detail normal at uv / 2; alpha = diffuse.a, discard !(a > 1e-4) (:262-284, :3414-3418); no SV_Target1.
float4 spd3_composite_detail_cutout(VSOut i, MaterialPass p, float u_scale) {
    const float2 uv = float2(i.uv.x * u_scale, i.uv.y);
    const float a = bp_tex(p, 0u, uv).a;
    if (a <= 9.99999975e-05f) discard;   // fcmp ugt: NaN keeps the pixel
    const BplFrame f = bpl_frame(i);
    const float3 n = bpl_detail_normal(f, bp_tex(p, 3u, uv).rg, bp_tex(p, 4u, i.uv * 0.5f).rg);
    return float4(spd3_volume_lit(i, f, bpl_composite_surface_at(i, p, uv, n), float3(0.0f, 0.0f, 0.0f)).rgb, max(a, 0.0f));
}

// The capture meters' flat material (ps_3CD356DA55A77727_e000_72293cacbc0c.ll:764-816, :891-900): constant albedo,
// specular (rgb x a), specular.a and roughness per variant, cavity and the metal factor 1; the normal map (k 0) and the
// colour map (k 1) at uv x `uv_scale`; emissive = colour.rgb x 0.673 x `emissive_scale`, alpha = colour.a^2.2 with the
// discard; no SV_Target1.
float4 spd3_flat_emissive_cutout(VSOut i, MaterialPass p, float2 uv_scale, float emissive_scale, float albedo, float spec,
                                 float spec_a, float rough) {
    const float2 uv = i.uv * uv_scale;
    const float4 colour = bp_tex(p, 1u, uv);
    const float a = saturate(bpl_pow22(colour.a));
    if (a <= 9.99999975e-05f) discard;   // fcmp ugt: NaN keeps the pixel
    const BplFrame f = bpl_frame(i);
    BplSurface s;
    s.albedo = albedo;
    s.spec = spec;
    s.spec_a = spec_a;
    s.rough = rough;
    s.cavity = 1.0f;
    s.metal_keep = 1.0f;
    s.n = bpl_mapped_normal(f, bp_tex(p, 0u, uv).rg);
    return float4(spd3_volume_lit(i, f, s, colour.rgb * 0.673048854f * emissive_scale).rgb, a);
}

// The payload decal's flat material (ps_A257633059725A47_e000_16fd57943531.ll:733-759, :853-869): the colour map (k 0)
// at (u, 4 v) x COLOR as the albedo, the specular 0.0254 lerped to 0.1017 by it, specular.a 0.1835, roughness 0.4318,
// the vertex normal; alpha = COLOR.a x colour.a^2.2 with the discard; no emissive, no SV_Target1.
float4 spd3_flat_tinted_cutout(VSOut i, MaterialPass p) {
    const float4 colour = bp_tex(p, 0u, float2(i.uv.x, i.uv.y * 4.0f));
    const float a = saturate(i.vtxalpha * bpl_pow22(colour.a));
    if (a <= 9.99999975e-05f) discard;   // fcmp ugt: NaN keeps the pixel
    const BplFrame f = bpl_frame(i);
    BplSurface s;
    s.albedo = colour.rgb * i.vtxcol;
    s.spec = (0.0254251771f - s.albedo * 0.0254251771f) + s.albedo * 0.101700708f;
    s.spec_a = 0.183500007f;
    s.rough = 0.431800008f;
    s.cavity = 1.0f;
    s.metal_keep = 1.0f;
    s.n = f.n0;
    return float4(spd3_volume_lit(i, f, s, float3(0.0f, 0.0f, 0.0f)).rgb, a);
}

// A float4 colour matparam (rgb at byte_offset) as the PS linearises it: pow(saturate(c), 2.2).
float3 spd3_srgb_param(MaterialPass p, uint byte_offset) {
    return bpl_pow22(float3(bp_matparam(p, byte_offset), bp_matparam(p, byte_offset + 4u), bp_matparam(p, byte_offset + 8u)));
}

// Body 48ee5fd1e0's surface (ps_A9CA5CA9862D693D_e000_a7835349a1de.ll:806-921): the composite maps at (4 u, v), the
// albedo times COLOR, no detail normal. Layer 1's emissive map is masked by saturate(BLEND.x * 100) *
// saturate(blend_mask_offset + 1); the mask also adds to the metal factor, and the emissive term seeds the decal
// accumulator. k 0 = composite_diffuse, 1 = composite_specular, 2 = composite_components, 3 = composite_normals,
// 4 = the emissive map; matparamcb dword 0 the mask offset, 4-6 the tint (sRGB), 8 the intensity.
float4 spd3_composite_emissive_mask(VSOut i, MaterialPass p) {
    const float2 uv = float2(i.uv.x * 4.0f, i.uv.y);
    const BplFrame f = bpl_frame(i);
    const float4 spec = bp_tex(p, 1u, uv);
    const float4 comp = bp_tex(p, 2u, uv);
    const float mask = saturate(i.blend.x * 100.0f) * saturate(bp_matparam(p, 0u) + 1.0f);
    const float3 emissive = bp_matparam(p, 32u) * bp_tex(p, 4u, uv).rgb * spd3_srgb_param(p, 16u) * mask;
    BplSurface s;
    s.albedo = bp_tex(p, 0u, uv).rgb * i.vtxcol;
    s.spec = spec.rgb * spec.a;
    s.spec_a = spec.a;
    s.rough = comp.x;
    s.cavity = comp.y;
    s.metal_keep = mask + saturate(1.0f - comp.z);
    s.n = bpl_mapped_normal(f, bp_tex(p, 3u, uv).rg);
    return spd3_volume_lit(i, f, s, emissive);
}

// Body 8ee12f6c42's surface (ps_03F1BC7BDD2C4671_e000_d77671915fae.ll:807-1050): the composite at uv with four
// layers over it. Layer 1 (BLEND.x x the tint mask) swaps in a tinted metal (albedo tint, F0 0.986 tint + 0.00986,
// specular.a 0.986, metal factor 1) and fades layer 0's emissive by 0.1 towards the sight bead's; layer 2 (BLEND.y x
// overheat x scale) adds its emissive and metal factor; layer 3 (BLEND.z x fire x scale) max-blends toward its
// emissive and a metal factor of 1. k 0 = composite_diffuse, 1 = composite_specular, 2 = composite_components, 3 =
// composite_normals, 4 = the tint mask, 5 = overheat, 6 = sight bead, 7 = fire, 8 = action emissive. matparamcb
// dwords: 0-2 layer 1's albedo tint, 4 / 7 layer 3 / 2's mask scale, 5 / 6 layer 3 / 2's emissive intensity, 8-10 /
// 12-14 their tints, 16 layer 0's intensity, 20-22 its tint. Opaque, lights gated on 0x8.
float4 spd3_weapon_layers(VSOut i, MaterialPass p) {
    const BplFrame f = bpl_frame(i);
    const float4 spec = bp_tex(p, 1u, i.uv);
    const float3 comp = bp_tex(p, 2u, i.uv).rgb;
    const float3 sight = bp_tex(p, 6u, i.uv).rgb * float3(6.69930267f, 30.0f, 1.28961396f);
    const float3 tint1 = spd3_srgb_param(p, 0u);
    const float3 spec1 = tint1 * 0.986000001f + (0.00985999964f - tint1 * 0.00985999964f);

    const float w1 = saturate(i.blend.x) * saturate(bp_tex(p, 4u, i.uv).r);
    const float fade = w1 * 0.100000001f;
    float3 emissive = bp_matparam(p, 64u) * bp_tex(p, 8u, i.uv).rgb * spd3_srgb_param(p, 80u) * (1.0f - fade) + sight * fade;
    float metal = (1.0f - w1) * saturate(1.0f - comp.z) + w1;

    const float w2 = saturate(i.blend.y) * saturate(bp_matparam(p, 28u) * bp_tex(p, 5u, i.uv).r);
    metal += w2;
    emissive += spd3_srgb_param(p, 48u) * bp_matparam(p, 24u) * w2;

    const float w3 = saturate(i.blend.z) * saturate(bp_matparam(p, 16u) * bp_tex(p, 7u, i.uv).r);
    const float3 emissive3 = spd3_srgb_param(p, 32u) * bp_matparam(p, 20u);
    emissive = max(emissive, (emissive3 - emissive) * w3 + emissive);

    BplSurface s;
    s.albedo = (1.0f - w1) * bp_tex(p, 0u, i.uv).rgb + w1 * tint1;
    s.spec = spec.rgb * spec.a * (1.0f - w1) + w1 * spec1;
    s.spec_a = (1.0f - w1) * spec.a + w1 * 0.986000001f;
    s.rough = comp.x;
    s.cavity = comp.y;
    s.metal_keep = max(metal, (1.0f - metal) * w3 + metal);
    s.n = bpl_mapped_normal(f, bp_tex(p, 3u, i.uv).rg);
    return spd3_volume_lit(i, f, s, emissive);
}

// Body 3e118d233e's surface (ps_533369F2997C8F29_e000_6141f8456948.ll:776-850): two colour swatches, the wave map as
// a detail normal on the vertex frame at uv. k 0 = the detail normal, 1 = the albedo swatch, 2 = the specular one;
// specular.a 0.1, cavity and the metal factor 1, the roughness each variant's constant.
float4 spd3_swatch(VSOut i, MaterialPass p, float rough) {
    const BplFrame f = bpl_frame(i);
    const float2 rg = bp_tex(p, 0u, i.uv).rg;
    const float3 d = float3(rg * 0.100000001f - 0.0500000007f, (bpl_unpack_z(bpl_unpack_xy(rg)) - 1.0f) * 0.0500000007f + 1.0f);
    const float3 n = d.x * f.t + d.y * f.b + d.z * f.n0;
    BplSurface s;
    s.albedo = bp_tex(p, 1u, i.uv).rgb;
    const float3 tint = bp_tex(p, 2u, i.uv).rgb * 0.100000001f;
    s.spec = (tint - tint * s.albedo) * 0.25f + tint * s.albedo;
    s.spec_a = 0.100000001f;
    s.rough = rough;
    s.cavity = 1.0f;
    s.metal_keep = 1.0f;
    s.n = n * rsqrt(dot(n, n));
    return spd3_volume_lit(i, f, s, float3(0.0f, 0.0f, 0.0f));
}

// Body a8163d9caa's surface (ps_948ABCAD0CB7FC91_e000_ff8eb94b99d8.ll:721-779): layer 0 the invisible tile (no
// albedo, coverage tile.a^2.2), layer 1 at BLEND.x the scrolling arrow mask (v + voffset) as emissive and coverage
// COLOR.a^2 * mask.a^2.2, constant colours times COLOR; the vertex normal; discard !(coverage > 1e-4); the
// RT_LIGHTS_VOLUME light gate; rgb FMin 11000, a = coverage (:3140-3153). k 0 = cmn_invisible_a_tile_clr, 1 =
// fx_mpl_catapult_strip_arrow_msk; matparam 0 the v offset, 4 the emissive intensity. `tint` is the variant's
// layer-1 emissive colour.
float4 spd3_scroll_mask(VSOut i, MaterialPass p, float3 tint) {
    const float tile_a = bp_tex(p, 0u, i.uv).a;
    const float4 mask = bp_tex(p, 1u, float2(i.uv.x, i.uv.y + bp_matparam(p, 0u)));
    const float intensity = bp_matparam(p, 4u);
    const float3 colour = i.vtxcol;
    const float w = saturate(i.blend.x);
    const float coverage = (1.0f - w) * saturate(bpl_pow22(tile_a)) + w * saturate(i.vtxalpha * i.vtxalpha * bpl_pow22(mask.a));
    if (coverage <= 9.99999975e-05f) discard;   // fcmp ugt: NaN keeps the pixel
    const float3 emissive = colour * tint * mask.rgb * intensity * w;
    const BplFrame f = bpl_frame(i);
    BplSurface s;
    s.albedo = colour * float3(0.0150489239f, 0.0455749072f, 0.0684781373f) * w;
    s.spec = w * 0.317348838f;
    s.spec_a = w * 0.502099991f;
    s.rough = (1.0f - w) * 0.447210014f + w * 0.150199994f;
    s.cavity = 1.0f;
    s.metal_keep = 1.0f;
    s.n = f.n0;
    return float4(min(spd3_volume_radiance(i, f, s, emissive, RT_LIGHTS_VOLUME), 11000.0f), max(coverage, 0.0f));
}

// The disc's SGMaterialParams surface (ps_1777E9278358BB8A_e006_fc2d07ec8045.ll:964-1012), before the metal split.
struct Spd3DiscSurface {
    float3 albedo;          // basecolor.intensity x .tint x the basecolor map
    float  metal;           // saturate(spec.r + metallicoffset)
    float  rough;           // max(spec.g x sqrtroughness, 0.001)
    float  tint_mix;        // saturate(spec.b + basecolortintoffset)
    float  diffuse_scale;   // saturate(spec.a x diffuseintensity)
    float  cavity;          // scales the volume's diffuse
    float  spec_occ;        // scales every specular term but the volume's lobes
    float2 ssao;            // the SSAO prepass pair: x the diffuse terms, y the specular ones; (1, 1) without it
    float3 emissive;
    float3 n;
};

// :2225-2338: the volume's lobe toward n without the 1 / pi the caller folds into the albedo.
float spd3_disc_lobe(float t0, float3 v, float3 n) {
    if (!(t0 > 0.0f)) return 0.0f;
    const float len = sqrt(dot(v, v));
    const float ndl = (dot(v / len, n) + 1.0f) * 0.5f;
    const float r2 = len * 2.0f / t0;
    const float r = len / t0;
    const float q = (1.0f - r) / (r + 1.0f);
    return ((1.0f - q) * (r2 + 2.0f) * exp2(log2(abs(ndl)) * (r2 + 1.0f)) + q) * t0;
}

// The disc's SV_Target0 (fc2d07ec8045.ll:1145-4562). Unlike spd3_volume_radiance_with: F0 is the metal split's,
// lerped toward its overlay blend with the albedo; the AO pair's occlusion and the SG weight take their own forms;
// the volume's specular samples the world axes (flipped toward n) at roughness^2 >= 0.25 under k_world_ambient_spec;
// the probe takes an analytic environment BRDF and no metal or specular gate; nothing clamps the sum. The clustered
// decals (:1013-1886) and SV_Target1 (velocity) are not modelled. `gate` is the lights' class flag (0x10 in
// 9e4a9f2ff4b5).
float3 spd3_disc_radiance(VSOut i, Spd3DiscSurface d, uint gate = RT_LIGHTS_STATIC) {
    const BplFrame f = bpl_frame(i);
    const float3 n = d.n;
    const float rough = d.rough;
    const float r2 = rough * rough;

    // :1145-1214
    const float3 diffuse_albedo = (d.albedo - d.metal * d.albedo) * d.diffuse_scale;
    const float3 metal_a = d.metal * (d.albedo - 0.0299999993f);
    const float3 f0 = metal_a + 0.0299999993f;
    const float3 low = 1.0f - (float3)(f0 > 0.5f);
    const float3 overlay = saturate(d.albedo * 2.0f * f0 * low +
                                    (1.0f - low) * (1.0f - (1.0f - d.albedo) * 2.0f * (0.970000029f - metal_a)));
    const float3 spec = (overlay - f0) * d.tint_mix + f0;

    // :1215-1221
    const float4 sg = bpl_sgopts();
    const float sg_weight = saturate((rough - sg.x + sg.y) / sg.y);

    // :1222-1276, the AO pair at LIGHTUV against the reflection in the unnormalised (T, B, N) frame.
    const float3 r = -f.v - 2.0f * dot(-f.v, n) * n;
    const float3 luv = spd3_lightuv(i);
    float ao = 1.0f, occ = 1.0f;
    if (any(luv != 0.0f)) {
        const float2 ao0 = spd3_ao(i, 0u, luv).xy;
        const float2 ao1 = spd3_ao(i, 1u, luv).xy;
        const float3 b = cross(i.normal, i.tangent.xyz) * i.tangent.w;
        const float3 r_ts = float3(dot(r, i.tangent.xyz), dot(r, b), dot(r, i.normal));
        const float inv = rsqrt(dot(r_ts, r_ts));
        const float ty = r_ts.y * (0.99999994f - ao0.y * 1.99999988f);
        const float tz = (r_ts.z * 2.0f * inv - 1.0f) * (ao1.x * 1.99999988f - 0.99999994f);
        const float tx = ((0.99999994f - ao1.y * 1.99999988f) * r_ts.x + ty) * inv;
        occ = saturate(tz + ao0.x + tx);
        ao = saturate(ao0.x);
    }

    // :2136-2338, the four k_irradiance taps and the shadow volumes, as the template's.
    const float4x4 to_unit = spv_volume_transform(i);
    const float3 p3 = i.world;
    const float3 uvw = (p3.x * to_unit[0].xyz + p3.y * to_unit[1].xyz + p3.z * to_unit[2].xyz + to_unit[3].xyz) * 0.5f + 0.5f;
    const float3 t0 = spv_volume_tex(i, 0u, uvw).rgb;
    const float3 dc = t0 * 2.0f;
    const float3 vy = dc * (spv_volume_tex(i, 1u, uvw).rgb * 2.0f - 1.0f);
    const float3 vz = dc * (spv_volume_tex(i, 2u, uvw).rgb * 2.0f - 1.0f);
    const float3 vx = dc * (spv_volume_tex(i, 3u, uvw).rgb * 2.0f - 1.0f);
    const float2 shadows = spd3_volume_shadows(i, uvw);
    const float3 lobe = float3(spd3_disc_lobe(t0.r, float3(vx.r, vy.r, vz.r) * 0.5f, n),
                               spd3_disc_lobe(t0.g, float3(vx.g, vy.g, vz.g) * 0.5f, n),
                               spd3_disc_lobe(t0.b, float3(vx.b, vy.b, vz.b) * 0.5f, n));

    // :2350-2554, ComputeSHContribution's world axes, each flipped toward n, through GGX.
    const float rg = max(r2, 0.25f);
    const float a2 = rg * rg;
    const float k = (rg * 0.5f + 0.5f) * (rg * 0.5f + 0.5f);
    const float3 to_eye = camera_pos - i.world;
    const float3 v = to_eye * rsqrt(dot(to_eye, to_eye));
    const float spec_gate = saturate(dot(spec, float3(333.0f, 333.0f, 333.0f)));
    float3 vol_spec = float3(0.0f, 0.0f, 0.0f);
    [unroll] for (uint a = 0u; a < 3u; ++a) {
        float3 l = float3(a == 0u ? 1.0f : 0.0f, a == 1u ? 1.0f : 0.0f, a == 2u ? 1.0f : 0.0f);
        if (dot(l, n) < 0.0f) l = -l;
        const float3 radiance = max(l.x * 0.488602996f * vx + t0 * 0.282094985f + l.y * 0.488602996f * vy +
                                    l.z * 0.488602996f * vz, 0.0f) * 3.14159274f;
        const float ndl = saturate(dot(l, n));
        if (!(ndl > 0.0f)) continue;
        const float3 h = normalize(v + l);
        const float ndh = saturate(dot(n, h));
        const float nl = saturate(dot(n, l));
        const float nv = saturate(dot(n, v));
        const float gl = 1.0f / (sqrt(nl * nl * (1.0f - k) + k) + nl);
        const float gv = 1.0f / (sqrt(nv * nv * (1.0f - k) + k) + nv);
        const float t = ndh * ndh * (a2 - 1.0f) + 1.0f;
        const float dist = a2 / (t * t * 3.14159274f);
        const float3 fr = bpl_pow5(saturate(dot(l, h))) * (1.0f - spec) + spec;
        vol_spec += radiance * (gl * dist * gv * ndl * spec_gate * fr);
    }

    // :2555-2565
    const float3 diffuse = diffuse_albedo * 0.318309873f * (ao * d.ssao.x * d.cavity) * spv_world_ambient_irradiance() * lobe;
    float3 c = sg_weight * d.spec_occ * d.ssao.y * occ * bpl_world_ambient_spec() * vol_spec + diffuse;

    // :2566-2779, the reflection probe at lod 8 x roughness through the analytic environment BRDF.
    if (1.0f - sg_weight > 0.0f && i.probe < bpl_probe_count()) {
        const float3 dir = probe_box_direction(bpl_probe_box(i.probe), i.world, r);
        const float3 cube = bpl_probe_sample(i.probe, dir, rough * 8.0f);
        const float ndv = saturate(dot(n, f.v));
        const float ndv2 = ndv * ndv;
        const float bias = saturate(rough * 0.0306613445f + -0.0454747751f + 0.0238299724f / (r2 * rough + 0.0272458177f + ndv2));
        const float scale = saturate(0.991086423f - r2 * 0.363848269f + rough * 0.412367702f * ndv2 - r2 * 0.758634388f * ndv - bias);
        c += cube * ((1.0f - sg_weight) * d.spec_occ * d.ssao.y * occ) * (spec * scale + bias) * bpl_world_ambient_spec();
    }

    BplSurface s;
    s.albedo = diffuse_albedo;
    s.spec = spec;
    s.spec_a = 0.0f;
    s.rough = rough;
    s.cavity = 1.0f;
    s.metal_keep = 1.0f;
    s.n = n;
    const uint mask = spd3_light_mask(i);
    // The clustered lights take lerp(ssao, 1, their shadow strength) (:3677-3682); the preview's point and spot lights
    // carry none, so the full ssao.
    const float2 light_ao = float2(1.0f, d.spec_occ);
    c = c + bp_emissive(d.emissive) + spd3_punctual_lights_ao(i, s, shadows.y, gate, mask, light_ao * d.ssao) +
        spd3_dir_light_ao(i, s, shadows.x, gate, mask, light_ao, d.ssao);
    return bpl_perframe_fog(c, f.dist, i.world.y);
}

// The disc's surface maps (k 0 = basecolor, 1 = specular, 2 = emissive) and matparamcb fields at their SGMaterialParams
// byte offsets: basecolor tint 48 / intensity 60, metallicoffset 128, sqrtroughness 132, basecolortintoffset 136,
// diffuseintensity 140; the emissive tint, intensity and emissivescale where the variant's layout puts them. The vertex
// normal, no cavity or specular occlusion.
Spd3DiscSurface spd3_disc_surface(VSOut i, MaterialPass p, uint emissive_tint, uint emissive_intensity, uint emissive_scale) {
    const float4 base_tint = float4(bp_matparam(p, 48u), bp_matparam(p, 52u), bp_matparam(p, 56u), bp_matparam(p, 60u));
    const float4 spec = bp_tex(p, 1u, i.uv);
    Spd3DiscSurface d;
    d.albedo = base_tint.w * base_tint.xyz * bp_tex(p, 0u, i.uv).rgb;
    d.metal = saturate(spec.r + bp_matparam(p, 128u));
    d.rough = max(spec.g * bp_matparam(p, 132u), 0.00100000005f);
    d.tint_mix = saturate(spec.b + bp_matparam(p, 136u));
    d.diffuse_scale = saturate(spec.a * bp_matparam(p, 140u));
    d.cavity = 1.0f;
    d.spec_occ = 1.0f;
    d.ssao = float2(1.0f, 1.0f);
    const float3 e_tint = float3(bp_matparam(p, emissive_tint), bp_matparam(p, emissive_tint + 4u), bp_matparam(p, emissive_tint + 8u));
    d.emissive = bp_matparam(p, emissive_intensity) * e_tint * bp_matparam(p, emissive_scale) * bp_tex(p, 2u, i.uv).rgb;
    d.n = i.normal * rsqrt(dot(i.normal, i.normal));
    return d;
}
// SUVTransform at `at`: (uscale u + uoffset, vscale v + voffset + k_time0_x x scrollspeed). scrolldir is not read.
float2 spd3_uvtransform(VSOut i, MaterialPass p, uint at) {
    return float2(bp_matparam(p, at + 4u) * i.uv.x + bp_matparam(p, at + 12u),
                  bp_matparam(p, at + 8u) * i.uv.y + bp_matparam(p, at + 16u) + shader_time * bp_matparam(p, at + 24u));
}
// fc16a680064a's emissive (:964-1080): the emissive map at its own transform, plus the rim layer pow(edge, falloff)
// x intensity x tint x the rim map, edge = 1 - n.v (or n.v where layer0.rimlighting.invert is set), all x emissivescale.
float3 spd3_disc_rim_emissive(VSOut i, MaterialPass p, float3 n) {
    const float3 e_tint = float3(bp_matparam(p, 164u), bp_matparam(p, 168u), bp_matparam(p, 172u));
    const float3 emissive = bp_matparam(p, 176u) * e_tint * bp_tex(p, 2u, spd3_uvtransform(i, p, 224u)).rgb;
    const float3 to_eye = camera_pos - i.world;
    const float edge = saturate(1.0f - dot(to_eye / sqrt(dot(to_eye, to_eye)), n));
    const float base = asuint(bp_matparam(p, 340u)) != 0u ? 1.0f - edge : edge;
    const float rim = exp2(log2(base) * bp_matparam(p, 344u)) * bp_matparam(p, 336u);
    const float3 rim_tint = float3(bp_matparam(p, 324u), bp_matparam(p, 328u), bp_matparam(p, 332u));
    return (bp_tex(p, 3u, spd3_uvtransform(i, p, 400u)).rgb * rim_tint * rim + emissive) * bp_matparam(p, 784u);
}
// 4fa1655955e1's tangent-space normal map (:1085-1114), each axis scaled by layer0.normalmap.intensity, on the
// unnormalised (T, B, N) frame.
float3 spd3_disc_mapped_normal(VSOut i, float2 rg, float strength) {
    const float2 xy = rg * 2.0f - 1.0f;
    const float z = sqrt(saturate(1.0f - xy.y * xy.y - xy.x * xy.x)) - 1.0f;
    const float3 b = cross(i.normal, i.tangent.xyz) * i.tangent.w;
    const float3 n = xy.x * strength * i.tangent.xyz + xy.y * strength * b + (z * strength + 1.0f) * i.normal;
    return n * rsqrt(dot(n, n));
}
#endif
