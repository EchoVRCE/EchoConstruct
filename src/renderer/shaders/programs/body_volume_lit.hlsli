// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// The volume-lit dynamic bodies with lightmap AO (G-LIT-LM-VOL-REFL-MP): 89ef's frame, probe, clustered lights and
// cascades around an irradiance-volume diffuse and a three-lobe volume specular. Included by their modules.
#ifndef SPB_VOLUME_LIT
#define SPB_VOLUME_LIT

// k_ambient_lightmap_ao0 / ao1 (k = 0 / 1) at LIGHTUV. A level that leaves the map unbound reads the texel that
// decodes to the no-AO branch (a0 = sqrt(2 pi), the rest 0), as bpl_spec_occlusion keeps 1 there.
float4 spb_vlit_ao(VSOut i, uint k, float3 luv) {
    return bpl_lm(i, 3u + k, luv.z, k == 0u ? float4(1.0f, 0.5f, 0.0f, 0.0f) : float4(0.5f, 0.5f, 0.0f, 0.0f));
}

// :1025-1074, (the probe's occlusion on the reflection ray r, the diffuse occlusion) from AO0 / AO1; LIGHTUV all
// zero takes a0 = sqrt(2 pi), the rest 0.
float2 spb_vlit_occlusion(VSOut i, BplFrame f, float3 r) {
    const float3 luv = spv_lightuv(i);
    float a0 = 2.50662827f, a0y = 0.0f, a1x = 0.0f, a1y = 0.0f;
    if (any(luv != 0.0f)) {
        const float4 ao0 = spb_vlit_ao(i, 0u, luv);
        const float4 ao1 = spb_vlit_ao(i, 1u, luv);
        a0 = ao0.x * 2.50662827f;
        a0y = ao0.y * 2.89440489f - 1.44720244f;
        a1x = ao1.x * 2.89440489f - 1.44720244f;
        a1y = ao1.y * 2.89440489f - 1.44720244f;
    }
    const float3 r_ts = float3(r.x * f.t.x + r.y * f.t.y + r.z * f.t.z, r.x * f.b.x + r.y * f.b.y + r.z * f.b.z,
                               r.x * f.n0.x + r.y * f.n0.y + r.z * f.n0.z);
    const float a = a0 * 0.398942292f;
    return float2(saturate(((-(r_ts.x * a1y) - r_ts.y * a0y) + (r_ts.z * 2.0f - 1.0f) * a1x) * 0.690988302f + a), saturate(a));
}

// :1186-1222, one channel of the volume's diffuse before 1 / pi: t0 the DC, v the half-scaled directional term.
float spb_vlit_lobe(float t0, float3 v, float3 n) {
    if (!(t0 > 0.0f)) return 0.0f;
    const float len = sqrt(v.z * v.z + v.y * v.y + v.x * v.x);
    const float ndl = (dot(v / len, n) + 1.0f) * 0.5f;
    const float two_r = len * 2.0f / t0;
    const float r = len / t0;
    const float q = (1.0f - r) / (r + 1.0f);
    return ((1.0f - q) * (two_r + 2.0f) * exp2(log2(abs(ndl)) * (two_r + 1.0f)) + q) * t0;
}

// :1114-1183, the four k_irradiance taps and the two shadow volumes at the OBB's unit position: t0 the DC,
// (vx, vy, vz) = 2 t0 (2 (t3, t1, t2) - 1).
struct SpbVlitVolume {
    float3 t0, vx, vy, vz;
    float2 shadows;   // (dirshadow, lightshadow)
};
SpbVlitVolume spb_vlit_volume(VSOut i) {
    const float4x4 to_unit = spv_volume_transform(i);
    const float3 p3 = i.world;
    const float3 uvw = (p3.x * to_unit[0].xyz + p3.y * to_unit[1].xyz + p3.z * to_unit[2].xyz + to_unit[3].xyz) * 0.5f + 0.5f;
    SpbVlitVolume v;
    v.t0 = spv_volume_tex(i, 0u, uvw).rgb;
    const float3 dc = v.t0 * 2.0f;
    v.vy = dc * (spv_volume_tex(i, 1u, uvw).rgb * 2.0f - 1.0f);
    v.vz = dc * (spv_volume_tex(i, 2u, uvw).rgb * 2.0f - 1.0f);
    v.vx = dc * (spv_volume_tex(i, 3u, uvw).rgb * 2.0f - 1.0f);
    v.shadows = spv_volume_shadows(i, uvw);
    return v;
}

// The volume's diffuse lobe per channel at normal n, before 1 / pi.
float3 spb_vlit_diffuse(SpbVlitVolume v, float3 n) {
    return float3(spb_vlit_lobe(v.t0.r, float3(v.vx.r, v.vy.r, v.vz.r) * 0.5f, n),
                  spb_vlit_lobe(v.t0.g, float3(v.vx.g, v.vy.g, v.vz.g) * 0.5f, n),
                  spb_vlit_lobe(v.t0.b, float3(v.vx.b, v.vy.b, v.vz.b) * 0.5f, n));
}

// :2526-2604. The directional light k_irradiance_volume_idx names (-1: k_primary_dir_light, else the level table's
// entry), gated by flag 0x8 and the light mask but not by LPIDX's dl. Cascades where its shadow strength is above
// 0 and flag 0x100 is set or its bit in k_irrvol_dlshadow_bake_flags is clear; else dirshadow where flag 0x80 asks.
// The preview has a shadow strength (cascades) for the primary only. `gate` is the light class flag (0x8 or 0x10).
float3 spb_vlit_dir_light(VSOut i, BplSurface s, float3 eye, float dirshadow, uint gate) {
    const uint idx = spv_dir_light_idx(i);
    const uint bit = 1u << (idx & 31u);
    const uint2 baked = spv_dlshadow_baked_mask();
    const bool unbaked = ((baked.x & bit) | (idx > 31u ? baked.y & bit : 0u)) == 0u;
    RuntimeLight l;
    bool strength = false;
    if (idx == 0xFFFFFFFFu) {
        if (!sps_has_primary()) return float3(0.0f, 0.0f, 0.0f);
        l = sps_primary_light();
        strength = sps_primary_cascaded();
    } else {
        if (idx >= bpl_level_slots()) return float3(0.0f, 0.0f, 0.0f);
        l = bpl_level_light(idx);
    }
    if (rt_masked_out(l, gate, i.lpidx)) return float3(0.0f, 0.0f, 0.0f);
    const bool cascaded = strength && ((l.flags & 0x100u) != 0u || unbaked);
    const float shadow = cascaded ? sps_primary_cascade_shadow(i, dirshadow) : rt_unshadowed_primary(l, dirshadow);
    return bpl_dir_light_shade(i, s, eye, l, shadow);
}

// What the layered surfaces hand the volume lighting. s.spec is F0 (with the stock's 0.4914 on green), s.spec_a the
// specular level 0.03 + 0.97 metal, s.metal_keep the diffuse / probe gain.
struct SpbVlitSurface {
    BplSurface s;
    float3     emissive;
    float      ao;   // the AO map, times the lightmap AO's diffuse term
};

// :1098-3480 for surface v: the volume diffuse and three-lobe specular (x k_ggx_irradiance_intensity), the probe,
// the clustered lights, the directional light, the emissive, then the perframe fog (unless !fog). a = 1.
float4 spb_vlit_lit(VSOut i, BplFrame f, SpbVlitSurface v, uint gate = RT_LIGHTS_STATIC, bool fog = true) {
    const BplSurface s = v.s;
    const float3 eye = camera_pos;
    const float4 sg = bpl_sgopts();
    const float rough = max(s.rough, 0.00100000005f);
    const float r2 = rough * rough;
    const float3 r = -f.v - 2.0f * dot(-f.v, s.n) * s.n;
    const float2 occ = spb_vlit_occlusion(i, f, r);
    const float cutoff = saturate(sg.x - sg.y);
    const float sg_weight = (rough < sg.x && rough > cutoff) ? 1.0f - (sg.x - rough) / sg.y : (rough > cutoff ? 1.0f : 0.0f);

    const SpbVlitVolume vol = spb_vlit_volume(i);
    const float3 t0 = vol.t0, vx = vol.vx, vy = vol.vy, vz = vol.vz;
    const float2 shadows = vol.shadows;
    const float3 e = spb_vlit_diffuse(vol, s.n);

    // :1308-1467, the SH along three fixed tangent-space lobes, each through GGX.
    const float3 dirs[3] = { float3(-0.408248276f, -0.707106769f, 0.577350259f),
                             float3(-0.408248276f, 0.707106769f, 0.577350259f),
                             float3(0.816496611f, 0.0f, 0.577350259f) };
    const float3 to_eye = eye - i.world;
    const float3 vdir = to_eye * rsqrt(dot(to_eye, to_eye));
    const float a2 = r2 * r2;
    const float k = (r2 * 0.5f + 0.5f) * (r2 * 0.5f + 0.5f);
    const float ndv = saturate(dot(s.n, vdir));
    const float gv = 1.0f / (sqrt(ndv * ndv * (1.0f - k) + k) + ndv);
    const float spec_gate = saturate(dot(s.spec, float3(333.0f, 333.0f, 333.0f)));
    float3 spec = float3(0.0f, 0.0f, 0.0f);
    [unroll] for (uint d = 0u; d < 3u; ++d) {
        const float3 l = dirs[d].x * f.t + dirs[d].y * f.b + dirs[d].z * f.n0;
        const float3 c1 = l * 0.488602996f;
        const float3 radiance = max(c1.x * vx + t0 * 0.282094985f + c1.y * vy + c1.z * vz, 0.0f) * 3.14159274f;
        const float ndl = dot(l, s.n);
        if (!(ndl > 0.0f)) continue;
        const float3 h = normalize(vdir + l);
        const float3 fr = (bpl_pow5(saturate(dot(l, h))) * (1.0f - s.spec) + s.spec) * spec_gate;
        const float ndh = saturate(dot(s.n, h));
        const float t = ndh * ndh * (a2 - 1.0f) + 1.0f;
        const float dist = a2 / (t * t * 3.14159274f);
        const float sl = saturate(dot(s.n, l));
        const float gl = 1.0f / (sqrt(sl * sl * (1.0f - k) + k) + sl);
        spec += radiance * (fr * saturate(ndl) * (gl * dist * gv));
    }

    // :1468-1700, the reflection probe, box-projected, lod 8 sqrt(sat(rough^2 - 0.01)).
    float3 probe = float3(0.0f, 0.0f, 0.0f);
    if (sg_weight < 1.0f && i.probe < bpl_probe_count()) {
        const float q = sqrt(saturate(s.rough * s.rough - 0.00999999978f));
        const float3 dir = probe_box_direction(bpl_probe_box(i.probe), i.world, r);
        const float3 cube = bpl_probe_sample(i.probe, dir, q * 8.0f);
        const float3 fp = saturate(bpl_pow5(saturate(dot(s.n, f.v))) * (1.0f - s.spec) / ((saturate(q) + 0.00100000005f) * 2.0f + 1.0f) + s.spec);
        probe = occ.x * s.metal_keep * (1.0f - sg_weight) * cube * fp * spec_gate * bpl_world_ambient_spec();
    }

    const float3 punctual = bpl_punctual_lights(i, s, eye, shadows.y, gate);
    const float3 dir_light = spb_vlit_dir_light(i, s, eye, shadows.x, gate);
    const float3 diffuse = s.albedo * 0.318309873f * s.metal_keep * (1.0f - s.spec_a) * (occ.y * v.ao) * e * spv_world_ambient_irradiance();
    const float3 c = probe + bp_emissive(v.emissive) + punctual + dir_light + (diffuse + spec * sg_weight) * spv_ggx_irradiance_intensity();
    return float4(max(fog ? bpl_perframe_fog(c, f.dist, i.world.y) : c, 0.0f), 1.0f);
}

// Body ef40ea177b (ps_85CCD97522FD5F2B_e000_595214cc27e1.ll:797-1011): albedo / metal / roughness at uv, an AO map,
// and three layers by BLEND.xyz x sat(layerN_blend_mask_scale x mask): layer 1 tints the albedo, layers 2 and 3 add
// and blend tinted emissive over layer 0's map. k 0 = normals, 1 = albedo, 2 = layer 0 emissive, 3 = components
// (x metal, y roughness), 4 = AO, 5-7 = layer 1-3 blend masks.
float4 spb_vlit_layers3(VSOut i, MaterialPass p) {
    const BplFrame f = bpl_frame(i);
    const float2 nxy = bp_tex(p, 0u, i.uv).rg * 2.0f - 1.0f;
    const float nz = sqrt(saturate(1.0f - nxy.y * nxy.y - nxy.x * nxy.x));
    const float3 nm = (nxy.y * f.b + nxy.x * f.t) + nz * f.n0;
    const float3 n = nm * rsqrt(dot(nm, nm));

    const float3 albedo = bp_tex(p, 1u, i.uv).rgb;
    const float3 emissive_map = bp_tex(p, 2u, i.uv).rgb;
    const float2 comp = bp_tex(p, 3u, i.uv).xy;
    const float ao = bp_tex(p, 4u, i.uv).x;
    const float3 tint1 = float3(bp_matparam(p, 0u), bp_matparam(p, 4u), bp_matparam(p, 8u));
    const float3 tint0 = float3(bp_matparam(p, 96u), bp_matparam(p, 100u), bp_matparam(p, 104u));
    const float3 tint2 = float3(bp_matparam(p, 64u), bp_matparam(p, 68u), bp_matparam(p, 72u));
    const float3 tint3 = float3(bp_matparam(p, 48u), bp_matparam(p, 52u), bp_matparam(p, 56u));
    const float metal = comp.x;

    const float3 e0 = bp_matparam(p, 80u) * emissive_map * bpl_pow22(tint0);
    const float3 f0 = metal * (albedo - 0.0299999993f) + 0.0299999993f;
    const float3 e2 = bpl_pow22(tint2) * bp_matparam(p, 28u);
    const float3 e3 = bpl_pow22(tint3) * bp_matparam(p, 24u);
    const float m1 = saturate(i.blend.x) * saturate(bp_matparam(p, 16u) * bp_tex(p, 5u, i.uv).x);
    const float m2 = saturate(i.blend.y) * saturate(bp_matparam(p, 32u) * bp_tex(p, 6u, i.uv).x);
    const float m3 = saturate(i.blend.z) * saturate(bp_matparam(p, 20u) * bp_tex(p, 7u, i.uv).x);
    const float3 e = e2 * m2 + e0;

    SpbVlitSurface v;
    v.s.albedo = (1.0f - m1) * (albedo - metal * albedo) + m1 * bpl_pow22(tint1);
    v.s.spec = f0 * float3(0.5f, 0.491413265f, 0.5f);
    v.s.spec_a = metal * 0.970000029f + 0.0299999993f;
    v.s.rough = max(comp.y, 0.00100000005f);
    v.s.cavity = 1.0f;
    v.s.metal_keep = max(m2 + 1.0f, m2 + 1.0f - m2 * m3);
    v.s.n = n;
    v.emissive = max(e, (e3 - e) * m3 + e);
    v.ao = ao;
    return spb_vlit_lit(i, f, v);
}

// Body a21d56a46d (ps_722FF391AF38DDD7_e000_f99c0fd7b123.ll): a map-less translucent emissive on its irradiance volume.
// Layer 1 (m = sat(BLEND.x) sat(mask)) carries all of it: albedo pow22(tint0) x COLOR, glow 15 COLOR x map0 x
// pow22(tint1), and alpha from the scrolled map1, COLOR.a^2 and the three alphas; layer 0's alpha is
// COLOR.a x pow(0, 2.2) = 0. Discard at alpha <= 1e-4 (:650-765). Lit diffuse only, no fog (:766-2353): the volume
// lobe x AO0's diffuse occlusion, the clustered lights and the volume's directional light under gate 0x10. The
// alpha fades to 0 within 1 cm of the scene depth behind it, linearised by k_projection_a / b (:2354-2379).
// k 0 = scrolled colour map, 1 = scrolled alpha map, 2 = layer 1 mask.
float4 spb_vlit_soft_1t(VSOut i, MaterialPass p) {
    const float t = spv_time();
    const float4 s1 = bp_tex(p, 0u, float2(i.uv.x * 0.5f, t * 0.600000024f + i.uv.y));
    const float s2 = bp_tex(p, 1u, float2(t * 0.169047311f + i.uv.x, t * 0.362523109f + i.uv.y * 2.0f)).r;
    const float mask = bp_tex(p, 2u, float2(i.uv.x, bp_matparam(p, 32u) + i.uv.y)).r;
    const float4 tint0 = float4(bp_matparam(p, 0u), bp_matparam(p, 4u), bp_matparam(p, 8u), bp_matparam(p, 12u));
    const float4 tint1 = float4(bp_matparam(p, 16u), bp_matparam(p, 20u), bp_matparam(p, 24u), bp_matparam(p, 28u));

    const float m = saturate(i.blend.x) * saturate(mask);
    const float3 albedo = bpl_pow22(tint0.rgb) * i.vtxcol;
    const float3 glow = i.vtxcol * 15.0f * s1.rgb * bpl_pow22(tint1.rgb);
    const float alpha = m * saturate(s2 * (i.vtxalpha * i.vtxalpha * bpl_pow22(tint0.a) * bpl_pow22(s1.a) * bpl_pow22(tint1.a)));
    if (alpha <= 9.99999975e-05f) discard;

    const float3 n = i.normal * rsqrt(dot(i.normal, i.normal));
    const float3 eye = camera_pos;
    BplSurface s;
    s.albedo = albedo * m;
    s.spec = float3(0.0f, 0.0f, 0.0f);
    s.spec_a = 0.0f;
    s.rough = 1.0f;
    s.cavity = 1.0f;
    s.metal_keep = 1.0f;
    s.n = n;
    const SpbVlitVolume vol = spb_vlit_volume(i);
    const float3 luv = spv_lightuv(i);
    const float occ = saturate((any(luv != 0.0f) ? spb_vlit_ao(i, 0u, luv).x * 2.50662827f : 2.50662827f) * 0.398942292f);
    const float3 ambient = albedo * 0.318309873f * occ * spv_ggx_irradiance_intensity() * spb_vlit_diffuse(vol, n) *
                           spv_world_ambient_irradiance();
    const float3 c = spb_vlit_dir_light(i, s, eye, vol.shadows.x, RT_LIGHTS_VOLUME) +
                     bpl_punctual_lights(i, s, eye, vol.shadows.y, RT_LIGHTS_VOLUME) + (ambient + bp_emissive(glow)) * m;


    const float2 ab = spv_depth_linear_ab();
    const float scene_lin = ab.y / (spv_scene_depth(uint2(i.clip.xy)) - ab.x);
    const float fade = saturate((scene_lin - dot(i.world - eye, spv_eye_forward())) * 100.0f);
    return float4(min(max(c, 0.0f), 11000.0f), max(fade * alpha, 0.0f));
}

#endif
