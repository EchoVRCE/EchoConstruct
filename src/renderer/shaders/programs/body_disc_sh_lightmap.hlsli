// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// The arena shadersets' lightmapped disc body (ps_15452003B5EDFAB6_e019_5526a45a7acf.ll): e17bf3322ab1's
// Texture2DArray surface lit as 220c2302a691 is, except that the lightmap holds four SH slices per set
// (k_ambient_lightmaps at LIGHTUV.z x 4 + k, :2182-2198) read through the disc's volume law: the DC lobe toward n and
// the three world axes through GGX (spd3_disc_radiance's forms). Included by their modules.
#ifndef SPB_DISC_SH_LIGHTMAP
#define SPB_DISC_SH_LIGHTMAP

// spd3_disc_lobe and spd3_uvtransform, which the static model's inputs do not include.
float spb_dsl_lobe(float t0, float3 v, float3 n) {
    if (!(t0 > 0.0f)) return 0.0f;
    const float len = sqrt(dot(v, v));
    const float ndl = (dot(v / len, n) + 1.0f) * 0.5f;
    const float r2 = len * 2.0f / t0;
    const float r = len / t0;
    const float q = (1.0f - r) / (r + 1.0f);
    return ((1.0f - q) * (r2 + 2.0f) * exp2(log2(abs(ndl)) * (r2 + 1.0f)) + q) * t0;
}
float2 spb_dsl_uvtransform(VSOut i, MaterialPass p, uint at) {
    return float2(bp_matparam(p, at + 4u) * i.uv.x + bp_matparam(p, at + 12u),
                  bp_matparam(p, at + 8u) * i.uv.y + bp_matparam(p, at + 16u) + shader_time * bp_matparam(p, at + 24u));
}

// k 0 = basecolor, 1 = specular, 2 = the normal map (sampled at normal_uv); all at slice ARRAYTEXIDX and scaled by
// valid = (uint(slice) != ~0). `emissive` is the decal loop's starting emissive, `albedo_scale` multiplies the
// basecolor (08dbca9a9519: COLOR.rgb), `gate` is the lights' flag, and `occlusion` is (cavity, specular occlusion):
// height_occlusion.gb x valid, or 1 where the material has no such map (08dbca9a9519).
// A layer's normal from its map's .rg (sampled by the caller: the generator reads each slot's literal k).
float3 spb_dsl_normal_rg(VSOut i, float2 rg, float valid, float strength) {
    const float3 b_raw = cross(i.normal, i.tangent.xyz) * i.tangent.w;
    const float2 xy = rg * valid * 2.0f - 1.0f;
    const float z = sqrt(saturate(1.0f - xy.y * xy.y - xy.x * xy.x)) - 1.0f;
    const float3 n = xy.x * strength * i.tangent.xyz + xy.y * strength * b_raw + (z * strength + 1.0f) * i.normal;
    return n * rsqrt(dot(n, n));
}
float3 spb_dsl_normal(VSOut i, MaterialPass p, float2 normal_uv) {
    const float slice = float(i.arraytexidx);
    const float valid = uint(slice) != 0xFFFFFFFFu ? 1.0f : 0.0f;
    return spb_dsl_normal_rg(i, bp_tex_array(p, 2u, normal_uv, slice).rg, valid, bp_matparam(p, 164u));
}

// A layer's surface from its basecolor .rgb and specular map (sampled by the caller; the map x valid): tint and
// intensity at tint_at, metallicoffset, sqrtroughness, basecolortintoffset, diffuseintensity at spec_at.
struct SpbDslSurface {
    float3 albedo;
    float  metal, rough, tint_mix, diffuse_scale;
};
SpbDslSurface spb_dsl_layer(MaterialPass p, float valid, float3 base_rgb, float4 spec_map, uint tint_at, uint spec_at,
                            float3 albedo_scale) {
    const float4 base_tint = float4(bp_matparam(p, tint_at), bp_matparam(p, tint_at + 4u), bp_matparam(p, tint_at + 8u),
                                    bp_matparam(p, tint_at + 12u));
    SpbDslSurface s;
    s.albedo = base_tint.xyz * valid * albedo_scale * base_tint.w * base_rgb;
    s.metal = saturate(spec_map.r + bp_matparam(p, spec_at));
    s.rough = max(spec_map.g * bp_matparam(p, spec_at + 4u), 0.00100000005f);
    s.tint_mix = saturate(spec_map.b + bp_matparam(p, spec_at + 8u));
    s.diffuse_scale = saturate(spec_map.a * bp_matparam(p, spec_at + 12u));
    return s;
}

// The body lit with the surface and the world normal n; `aniso` (spb_dsl_aniso's) turns on the anisotropic lobe
// in the SH loop and the lights and bends the probe's reflection.
float3 spb_dsl_lit(VSOut i, MaterialPass p, SpbDslSurface surface, float3 n, float3 emissive, uint gate, float2 occlusion,
                  float4 aniso = float4(0.0f, 0.0f, 0.0f, 0.0f)) {
    const BplFrame f = bpl_frame(i);
    const float3 albedo = surface.albedo;
    const float metal = surface.metal;
    const float rough = surface.rough;
    const float tint_mix = surface.tint_mix;
    const float diffuse_scale = surface.diffuse_scale;
    const float cavity = occlusion.x;
    const float spec_occ = occlusion.y;

    const float3 b_raw = cross(i.normal, i.tangent.xyz) * i.tangent.w;

    const float r2 = rough * rough;
    const float3 diffuse_albedo = (albedo - metal * albedo) * diffuse_scale;
    const float3 metal_a = metal * (albedo - 0.0299999993f);
    const float3 f0 = metal_a + 0.0299999993f;
    const float3 low = 1.0f - (float3)(f0 > 0.5f);
    const float3 overlay = saturate(albedo * 2.0f * f0 * low +
                                    (1.0f - low) * (1.0f - (1.0f - albedo) * 2.0f * (0.970000029f - metal_a)));
    const float3 spec = (overlay - f0) * tint_mix + f0;

    const float4 sg = bpl_sgopts();
    const float sg_weight = saturate((rough - sg.x + sg.y) / sg.y);

    const float3 r = -f.v - 2.0f * dot(-f.v, n) * n;
    const float3 luv = float3(i.lightuv, float(i.lightset));
    float occ = 1.0f;
    if (any(luv != 0.0f)) {
        const float2 ao0 = bpl_lm(i, 3u, luv.z, float4(1.0f, 0.5f, 0.0f, 0.0f)).xy;
        const float2 ao1 = bpl_lm(i, 4u, luv.z, float4(0.5f, 0.5f, 0.0f, 0.0f)).xy;
        const float3 r_ts = float3(dot(r, i.tangent.xyz), dot(r, b_raw), dot(r, i.normal));
        const float inv = rsqrt(dot(r_ts, r_ts));
        const float ty = r_ts.y * (0.99999994f - ao0.y * 1.99999988f);
        const float tz = (r_ts.z * 2.0f * inv - 1.0f) * (ao1.x * 1.99999988f - 0.99999994f);
        const float tx = ((0.99999994f - ao1.y * 1.99999988f) * r_ts.x + ty) * inv;
        occ = saturate(tz + ao0.x + tx);
    }

    // :2182-2338, the four SH slices: t0 the DC term, then y, z, x as the disc's volume reads them.
    const float lm_slice = float(i.lightset) * 4.0f;
    const float4 none = float4(0.0f, 0.0f, 0.0f, 0.0f);
    const float3 t0 = bpl_lm(i, 0u, lm_slice, none).rgb;
    const float3 dc = t0 * 2.0f;
    const float3 vy = dc * (bpl_lm(i, 0u, lm_slice + 1.0f, none).rgb * 2.0f - 1.0f);
    const float3 vz = dc * (bpl_lm(i, 0u, lm_slice + 2.0f, none).rgb * 2.0f - 1.0f);
    const float3 vx = dc * (bpl_lm(i, 0u, lm_slice + 3.0f, none).rgb * 2.0f - 1.0f);
    const float3 lobe = float3(spb_dsl_lobe(t0.r, float3(vx.r, vy.r, vz.r) * 0.5f, n),
                               spb_dsl_lobe(t0.g, float3(vx.g, vy.g, vz.g) * 0.5f, n),
                               spb_dsl_lobe(t0.b, float3(vx.b, vy.b, vz.b) * 0.5f, n));

    const float rg = max(r2, 0.25f);
    const float a2 = rg * rg;
    const float k = (rg * 0.5f + 0.5f) * (rg * 0.5f + 0.5f);
    const float3 to_eye = camera_pos - i.world;
    const float3 v = to_eye * rsqrt(dot(to_eye, to_eye));
    const float spec_gate = saturate(dot(spec, float3(333.0f, 333.0f, 333.0f)));
    float3 sh_spec = float3(0.0f, 0.0f, 0.0f);
    [unroll] for (uint a = 0u; a < 3u; ++a) {
        float3 l = float3(a == 0u ? 1.0f : 0.0f, a == 1u ? 1.0f : 0.0f, a == 2u ? 1.0f : 0.0f);
        if (dot(l, n) < 0.0f) l = -l;
        const float3 radiance = max(l.x * 0.488602996f * vx + t0 * 0.282094985f + l.y * 0.488602996f * vy +
                                    l.z * 0.488602996f * vz, 0.0f) * 3.14159274f;
        const float ndl = saturate(dot(l, n));
        if (!(ndl > 0.0f)) continue;
        const float3 h = normalize(v + l);
        const float ndh = saturate(dot(n, h));
        const float nv = saturate(dot(n, v));
        const float gl = 1.0f / (sqrt(ndl * ndl * (1.0f - k) + k) + ndl);
        const float gv = 1.0f / (sqrt(nv * nv * (1.0f - k) + k) + nv);
        const float t = ndh * ndh * (a2 - 1.0f) + 1.0f;
        float dist = a2 / (t * t * 3.14159274f);
        if (aniso.w > 0.0f) dist = bpl_aniso_ggx_d(n, h, aniso, rg);
        const float3 fr = bpl_pow5(saturate(dot(l, h))) * (1.0f - spec) + spec;
        sh_spec += radiance * (gl * dist * gv * ndl * spec_gate * fr);
    }

    const float3 diffuse = diffuse_albedo * 0.318309873f * cavity * bpl_world_ambient() * lobe;
    // The AO pair occludes only the probe, as in 220c2302a691.
    float3 c = sg_weight * spec_occ * bpl_world_ambient_spec() * sh_spec + diffuse;

    if (1.0f - sg_weight > 0.0f && i.probe < bpl_probe_count()) {
        float3 probe_r = r;
        if (aniso.w > 0.0f) probe_r = bpl_aniso_bent_reflection(i, f.v, n, aniso);
        const float3 dir = probe_box_direction(bpl_probe_box(i.probe), i.world, probe_r);
        const float3 cube = bpl_probe_sample(i.probe, dir, rough * 8.0f);
        const float ndv = saturate(dot(n, f.v));
        const float ndv2 = ndv * ndv;
        const float bias = saturate(rough * 0.0306613445f + -0.0454747751f + 0.0238299724f / (r2 * rough + 0.0272458177f + ndv2));
        const float scale = saturate(0.991086423f - r2 * 0.363848269f + rough * 0.412367702f * ndv2 - r2 * 0.758634388f * ndv - bias);
        c += cube * ((1.0f - sg_weight) * spec_occ * occ) * (spec * scale + bias) * bpl_world_ambient_spec();
    }

    BplSurface s;
    s.albedo = diffuse_albedo;
    s.spec = spec;
    s.spec_a = 0.0f;
    s.rough = rough;
    s.cavity = 1.0f;
    s.metal_keep = 1.0f;
    s.n = n;
    const float pun_occ = bpl_lm(i, 2u, float(i.lightset), float4(1.0f, 1.0f, 1.0f, 1.0f)).x;
    if (aniso.w > 0.0f)
        c += bp_emissive(emissive) + bpl_punctual_lights_aniso(i, s, camera_pos, pun_occ, gate, spec_occ, aniso) +
             sps_dir_light_aniso(i, s, camera_pos, bpl_dir_occ(i), spec_occ, gate, aniso);
    else
        c += bp_emissive(emissive) + bpl_punctual_lights(i, s, camera_pos, pun_occ, gate, spec_occ) +
             sps_dir_light(i, s, camera_pos, bpl_dir_occ(i), spec_occ, gate);
    return bpl_perframe_fog(c, f.dist, i.world.y);
}

// Layer 0 (k 0 basecolor, k 1 specular) lit with the world normal n: spb_dsl_normal's, or the vertex normal where the
// material has no normal map (46fae7d2b07b).
float3 spb_dsl_rgb_n(VSOut i, MaterialPass p, float3 n, float3 emissive, float3 albedo_scale, uint gate,
                     float2 occlusion) {
    const float slice = float(i.arraytexidx);
    const float valid = uint(slice) != 0xFFFFFFFFu ? 1.0f : 0.0f;
    const SpbDslSurface surface = spb_dsl_layer(p, valid, bp_tex_array(p, 0u, i.uv, slice).rgb,
                                                bp_tex_array(p, 1u, i.uv, slice) * valid, 48u, 128u, albedo_scale);
    return spb_dsl_lit(i, p, surface, n, emissive, gate, occlusion);
}

float3 spb_disc_sh_lightmap_rgb(VSOut i, MaterialPass p, float2 normal_uv, float3 emissive, float3 albedo_scale,
                                uint gate, float2 occlusion) {
    return spb_dsl_rgb_n(i, p, spb_dsl_normal(i, p, normal_uv), emissive, albedo_scale, gate, occlusion);
}
// k 3 = height_occlusion.
float4 spb_disc_sh_lightmap(VSOut i, MaterialPass p, float2 normal_uv, float3 emissive) {
    const float slice = float(i.arraytexidx);
    const float valid = uint(slice) != 0xFFFFFFFFu ? 1.0f : 0.0f;
    const float2 occlusion = bp_tex_array(p, 3u, i.uv, slice).gb * valid;
    return float4(spb_disc_sh_lightmap_rgb(i, p, normal_uv, emissive, 1.0f, RT_LIGHTS_STATIC, occlusion), 1.0f);
}
// 0f3750b43aa0's emissive (:1043-1094): k 4 at UV and slice ARRAYTEXIDX x valid x layer0.emissive.tint (matparam
// 324) x .intensity (336) x emissivescale (688), the disc surface's layout.
float3 spb_dsl_emissive(VSOut i, MaterialPass p) {
    const float slice = float(i.arraytexidx);
    const float valid = uint(slice) != 0xFFFFFFFFu ? 1.0f : 0.0f;
    const float3 tint = float3(bp_matparam(p, 324u), bp_matparam(p, 328u), bp_matparam(p, 332u));
    return tint * valid * bp_matparam(p, 336u) * bp_matparam(p, 688u) * bp_tex_array(p, 4u, i.uv, slice).rgb;
}
#endif
