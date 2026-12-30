// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=eb1f9b99881b fn=sp_eb1f9b99881b
// @slots 18,19,20,22,21
// @param 12 0 layer0.basecolor.tint
// @param 13 1 layer0.basecolor.tint
// @param 14 2 layer0.basecolor.tint
// @param 15 0 layer0.basecolor.intensity
// @param 32 0 layer0.specular.metallicoffset
// @param 33 0 layer0.specular.sqrtroughness
// @param 34 0 layer0.specular.basecolortintoffset
// @param 35 0 layer0.specular.diffuseintensity
// @param 41 0 layer0.normalmap.intensity
// @param 61 0 layer0.normalmap.detailintensity
// @param 65 0 layer0.normalmap.detailuvtransform.uscale
// @param 66 0 layer0.normalmap.detailuvtransform.vscale
// @param 67 0 layer0.normalmap.detailuvtransform.uoffset
// @param 68 0 layer0.normalmap.detailuvtransform.voffset
// @param 70 0 layer0.normalmap.detailuvtransform.scrollspeed
// @oracle set=2529E3266E9B864C element=49 model=volume_static live=1
// 512618bf745e's body (ps_2529E3266E9B864C_e049_eb1f9b99881b.ll) plus a detail normal (k 4, :63-87): the detail
// map at the SUVTransform at @256, scaled by detailintensity around +Z, turned by the rotation that takes +Z to
// the intensity-scaled base normal (bpl_detail_ts_k's quaternion). As in 512618bf745e: 220c2302a691's body with
// the SSAO prepass's (diffuse, specular)
// occlusion at the pixel where k_enable_prepass is set (:1248-1261): x on the lightmap taps' Lambert and the
// lights' diffuse, y on the taps' GGX, the probe and the lights' specular. The directional light takes (1, 1)
// where the primary light casts its cascades (:3779). The clustered lights take the full pair, as the preview's
// carry no shadow strength (the stock's shadowed loop lerps it to 1 by that strength, :3026).
float3 sp_eb1f9b99881b_dir_light(VSOut i, BplSurface s, float dir_occ, float spec_occ, float2 ssao) {
    const float2 ao = float2(1.0f, spec_occ);
    const uint dl = (i.lpidx >> 8) & 0xFFu;
    if ((dl & 0x80u) != 0u) {
        const uint slot = dl & 0x7Fu;
        if (slot >= bpl_level_slots()) return float3(0.0f, 0.0f, 0.0f);
        const RuntimeLight l = bpl_level_light(slot);
        if (rt_masked_out(l, RT_LIGHTS_STATIC, i.lpidx)) return float3(0.0f, 0.0f, 0.0f);
        return bpl_dir_light_shade_ao(i, s, camera_pos, l, rt_unshadowed_primary(l, dir_occ), ao * ssao);
    }
    if (!sps_has_primary()) return float3(0.0f, 0.0f, 0.0f);
    const RuntimeLight l = sps_primary_light();
    if (rt_masked_out(l, RT_LIGHTS_STATIC, i.lpidx) || !rt_primary_reaches(i.lpidx, sps_primary_slot()))
        return float3(0.0f, 0.0f, 0.0f);
    const bool cascaded = sps_primary_cascaded();
    const float shadow = cascaded ? sps_primary_cascade_shadow(i, dir_occ) : rt_unshadowed_primary(l, dir_occ);
    return bpl_dir_light_shade_ao(i, s, camera_pos, l, shadow, cascaded ? ao : ao * ssao);
}
float3 sp_eb1f9b99881b_punctual_lights(VSOut i, BplSurface s, float pun_occ, float spec_occ, float2 ssao) {
    float3 sum = float3(0.0f, 0.0f, 0.0f);
    for (uint j = bpl_punctual_begin(); j < bpl_punctual_end(); ++j) {
        const RuntimeLight l = bpl_light(j);
        if (rt_masked_out(l, RT_LIGHTS_STATIC, i.lpidx)) continue;
        float3 radiance, l_dir;
        const float occ = (l.flags & RT_PUNCTUAL_OCC) != 0u ? pun_occ : 1.0f;
        if (!rt_punctual_radiance(l, i.world, occ, camera_pos, bpl_fog_density(), radiance, l_dir)) continue;
        const float ndl = dot(l_dir, s.n);
        if (ndl > 0.0f)
            sum += radiance * (saturate(ndl) * bpl_light_brdf_ao(s, normalize(camera_pos - i.world), l_dir, l.flags,
                                                                 ssao * float2(1.0f, spec_occ)));
    }
    return sum;
}
float4 sp_eb1f9b99881b(VSOut i, MaterialPass p) {
    const BplFrame f = bpl_frame(i);
    const float2 ssao = spv_ssao(i);
    const float slice = float(i.arraytexidx);
    const float valid = uint(slice) != 0xFFFFFFFFu ? 1.0f : 0.0f;
    const float4 base_tint = float4(bp_matparam(p, 48u), bp_matparam(p, 52u), bp_matparam(p, 56u), bp_matparam(p, 60u));
    const float4 spec_map = bp_tex_array(p, 1u, i.uv, slice) * valid;
    const float3 albedo = base_tint.xyz * valid * base_tint.w * bp_tex_array(p, 0u, i.uv, slice).rgb;
    const float metal = saturate(spec_map.r + bp_matparam(p, 128u));
    const float rough = max(spec_map.g * bp_matparam(p, 132u), 0.00100000005f);
    const float tint_mix = saturate(spec_map.b + bp_matparam(p, 136u));
    const float diffuse_scale = saturate(spec_map.a * bp_matparam(p, 140u));
    const float2 occlusion = bp_tex_array(p, 3u, i.uv, slice).gb * valid;
    const float cavity = occlusion.x;
    const float spec_occ = occlusion.y;

    const float3 b_raw = cross(i.normal, i.tangent.xyz) * i.tangent.w;
    const float strength = bp_matparam(p, 164u);
    const float2 xy = bp_tex_array(p, 2u, i.uv, slice).rg * valid * 2.0f - 1.0f;
    const float z = sqrt(saturate(1.0f - xy.y * xy.y - xy.x * xy.x)) - 1.0f;
    const float3 base = float3(xy * strength, z * strength + 1.0f);
    const float detail_k = bp_matparam(p, 244u);
    const float2 detail_uv = float2(bp_matparam(p, 260u) * i.uv.x + bp_matparam(p, 268u),
                                    bp_matparam(p, 264u) * i.uv.y + bp_matparam(p, 272u) + spv_time() * bp_matparam(p, 280u));
    const float2 dxy = bp_tex_array(p, 4u, detail_uv, slice).rg * valid * 2.0f - 1.0f;
    const float3 d = float3(dxy * detail_k, (sqrt(saturate(1.0f - dxy.y * dxy.y - dxy.x * dxy.x)) - 1.0f) * detail_k + 1.0f);
    const float rot_s = sqrt((base.z + 1.0f) * 2.0f);
    const float2 rot_q = float2(-base.y, base.x) / rot_s;
    const float rot_w = (base.z + 1.0f) / rot_s;
    const float rot_k = rot_w * rot_w - dot(rot_q, rot_q);
    const float qd = dot(rot_q, d.xy);
    const float3 nt = float3(2.0f * rot_q.x * qd + rot_q.y * d.z * 2.0f * rot_w + rot_k * d.x,
                             2.0f * rot_q.y * qd - rot_q.x * d.z * 2.0f * rot_w + rot_k * d.y,
                             rot_k * d.z + 2.0f * rot_w * (rot_q.x * d.y - rot_q.y * d.x));
    float3 n = nt.x * i.tangent.xyz + nt.y * b_raw + nt.z * i.normal;
    n *= rsqrt(dot(n, n));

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

    // :2119-2982, the five lightmap taps.
    const float rg = max(r2, 0.25f);
    const float a2 = rg * rg;
    const float k = (rg * 0.5f + 0.5f) * (rg * 0.5f + 0.5f);
    const float spec_gate = saturate(dot(spec, float3(333.0f, 333.0f, 333.0f)));
    const float3 ambient_diffuse = bpl_world_ambient() * (cavity * ssao.x);
    const float3 ambient_spec = bpl_world_ambient_spec() * (sg_weight * ssao.y);
    const float lm_slice = float(i.lightset) * 5.0f;
    float3 c = float3(0.0f, 0.0f, 0.0f);
    [unroll] for (uint t = 0u; t < 5u; ++t) {
        const float3 l = kGiBasis5[t].x * i.tangent.xyz + kGiBasis5[t].y * b_raw + kGiBasis5[t].z * i.normal;
        const float3 radiance = bpl_lm(i, 0u, lm_slice + float(t), float4(0.0f, 0.0f, 0.0f, 0.0f)).rgb * kGiBasis5TapWeight;
        const float ndl = saturate(dot(l, n));
        float3 lobe = float3(0.0f, 0.0f, 0.0f);
        if (ndl > 0.0f) {
            const float3 h = normalize(f.v + l);
            const float ndh = saturate(dot(n, h));
            const float nv = saturate(dot(n, f.v));
            const float gl = 1.0f / (sqrt(ndl * ndl * (1.0f - k) + k) + ndl);
            const float gv = 1.0f / (sqrt(nv * nv * (1.0f - k) + k) + nv);
            const float q = ndh * ndh * (a2 - 1.0f) + 1.0f;
            const float dist = a2 / (q * q * 3.14159274f);
            const float3 fr = bpl_pow5(saturate(dot(l, h))) * (1.0f - spec) + spec;
            lobe = (ndl * spec_occ * (gl * dist * gv) * spec_gate) * fr;
        }
        c += radiance * (lobe * ambient_spec + diffuse_albedo * 0.318309873f * ambient_diffuse * ndl);
    }

    if (1.0f - sg_weight > 0.0f && i.probe < bpl_probe_count()) {
        const float3 dir = probe_box_direction(bpl_probe_box(i.probe), i.world, r);
        const float3 cube = bpl_probe_sample(i.probe, dir, rough * 8.0f);
        const float ndv = saturate(dot(n, f.v));
        const float ndv2 = ndv * ndv;
        const float bias = saturate(rough * 0.0306613445f + -0.0454747751f + 0.0238299724f / (r2 * rough + 0.0272458177f + ndv2));
        const float scale = saturate(0.991086423f - r2 * 0.363848269f + rough * 0.412367702f * ndv2 - r2 * 0.758634388f * ndv - bias);
        c += cube * ((1.0f - sg_weight) * spec_occ * occ * ssao.y) * (spec * scale + bias) * bpl_world_ambient_spec();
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
    c += sp_eb1f9b99881b_punctual_lights(i, s, pun_occ, spec_occ, ssao) +
         sp_eb1f9b99881b_dir_light(i, s, bpl_dir_occ(i), spec_occ, ssao);
    return float4(bpl_perframe_fog(c, f.dist, i.world.y), 1.0f);
}
