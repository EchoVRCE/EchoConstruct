// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// The actor-customization body (PSForward of shadersets B82E85D6E02F041C / 430B176FF29C1ACC, model actor): the player
// chassis and cosmetics. matparamcb is SGMaterialParams with SCustomizationParams, SEmissiveParams (body rim, hit FX
// shield and stun, scrolling emissive) and isbody (496 bytes); the variants ported read no customization field (the
// tints, pattern, decal and numbers are composited into the maps). The lighting is the disc's family
// (spd3_disc_radiance: the volume's SH along the world axes, the analytic environment BRDF, no clamp) with a cloth
// lobe: clothmap .r lerps every specular from GGX toward a sheen lobe (.g its floor, .b its Fresnel weight) and the SG
// weight toward 1. The vertex COLOR drives the emissive: .r the hit FX, .g the eye tint (0 = the scrolling emissive),
// .b the hand glow (> 0.4 left, > 0.1 right). The preview carries neither OBJECTPOS nor UV2 / UV3 [I]: the hit FX
// project from the world xz, the scrolling emissive reads TEXCOORD1. SV_Target1 (velocity) is not modelled.
// Maps: k 0 basecolor, 1 specular, 2 normal, 3 heightao, 4 cloth, 5 emissive, 6 scrolling, 7 hit FX flow, 8 shield,
// 9 stun.
#ifndef SPB_ACTOR
#define SPB_ACTOR

float spba_mp(MaterialPass p, uint byte_offset) { return bp_matparam(p, byte_offset); }
float3 spba_mp3(MaterialPass p, uint byte_offset) {
    return float3(bp_matparam(p, byte_offset), bp_matparam(p, byte_offset + 4u), bp_matparam(p, byte_offset + 8u));
}

struct SpbActorSurface {
    float3 albedo;      // (base - base x metal) x spec.a, before the 1 / pi
    float3 f0;
    float  rough;       // max(spec.g, 0.001)
    float  sg_weight;   // the SG weight, lerped toward 1 by cloth.x
    float  cavity;      // heightao.g: the volume's diffuse
    float  spec_occ;    // heightao.b: every specular term
    float3 cloth;
    float3 n;
};

// eb5bcc4848d6.ll :810-890
SpbActorSurface spba_surface(VSOut i, MaterialPass p) {
    SpbActorSurface s;
    const float4 spec = bp_tex(p, 1u, i.uv);
    const float2 nm = bp_tex(p, 2u, i.uv).rg * 2.0f - 1.0f;
    const float z = sqrt(saturate(1.0f - nm.y * nm.y - nm.x * nm.x));
    const float3 b = cross(i.normal, i.tangent.xyz) * i.tangent.w;
    const float3 n = mad(z, i.normal, mad(nm.y, b, nm.x * i.tangent.xyz));
    s.n = n * rsqrt(dot(n, n));
    const float4 hao = bp_tex(p, 3u, i.uv);
    s.cloth = bp_tex(p, 4u, i.uv).rgb;
    const float3 base = bp_tex(p, 0u, i.uv).rgb;
    s.rough = max(spec.g, 0.00100000005f);
    s.f0 = ((base - 0.0299999993f + (1.0f - base) * s.cloth.x) * spec.r + 0.0299999993f) * ((base - 1.0f) * spec.b + 1.0f);
    s.albedo = (base - base * spec.r) * spec.a;
    const float4 sg = bpl_sgopts();
    const float w = saturate((s.rough - sg.x + sg.y) / sg.y);
    s.sg_weight = (1.0f - w) * s.cloth.x + w;
    s.cavity = hao.g;
    s.spec_occ = hao.b;
    return s;
}

// One light's specular, before saturate(N.L): GGX at `alpha` (roughness^2; the volume's lobes clamp it to 0.25) where
// cloth.x < 1, lerped by cloth.x toward the sheen lobe where cloth.x > 0. The anisotropic GGX branch is compiled out.
float3 spba_specular(SpbActorSurface s, float3 v, float3 l, float alpha) {
    const float3 h = normalize(v + l);
    const float ndh = saturate(dot(s.n, h));
    const float ndl = saturate(dot(s.n, l));
    const float ndv = saturate(dot(s.n, v));
    const float fp = bpl_pow5(saturate(dot(l, h)));
    const float gate = saturate(dot(s.f0, float3(333.0f, 333.0f, 333.0f)));
    const float a2 = alpha * alpha;
    float3 ggx = float3(0.0f, 0.0f, 0.0f);
    if (s.cloth.x < 1.0f) {
        const float k = (alpha * 0.5f + 0.5f) * (alpha * 0.5f + 0.5f);
        const float t = ndh * ndh * (a2 - 1.0f) + 1.0f;
        const float d = a2 / (t * t * 3.14159274f);
        const float gl = 1.0f / (sqrt(ndl * ndl * (1.0f - k) + k) + ndl);
        const float gv = 1.0f / (sqrt(ndv * ndv * (1.0f - k) + k) + ndv);
        ggx = gate * (gl * d * gv) * (fp * (1.0f - s.f0) + s.f0);
    }
    if (!(s.cloth.x > 0.0f)) return ggx;
    const float ndh2 = ndh * ndh;
    const float sin2 = 1.00000095f - ndh2;
    const float d = (exp2(-(ndh2 / sin2) / (a2 + 1.99999999e-06f) * 1.44269502f) * 4.0f / (sin2 * sin2) + s.cloth.y) *
                    (0.318309873f / ((a2 + 9.99999997e-07f) * 4.0f + s.cloth.y));
    const float vis = 0.25f / (ndl + ndv - ndl * ndv);
    const float3 sheen = gate * (d * vis) * ((1.0f - s.f0) * s.cloth.z * fp + s.f0);
    return (sheen - ggx) * s.cloth.x + ggx;
}

// :3880-3990, the clustered lights' copies: the diffuse (no Fresnel split) and the specular x the specular occlusion.
float3 spba_light(SpbActorSurface s, float3 v, float3 l, uint flags) {
    const float ndl = saturate(dot(l, s.n));
    float3 c = (flags & RT_DIFFUSE) != 0u ? s.albedo * 0.318309873f * ndl : float3(0.0f, 0.0f, 0.0f);
    if ((flags & RT_SPECULAR) != 0u && ndl > 0.0f)
        c += spba_specular(s, v, l, s.rough * s.rough) * (ndl * s.spec_occ);
    return c;
}

// :2297-3130: the light k_irradiance_volume_idx names, picked, gated and shadowed as spd3_dir_light_ao's.
float3 spba_dir_light(VSOut i, SpbActorSurface s, float dirshadow, uint gate, uint light_mask) {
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
    const float fog = (l.flags & RT_FOG) != 0u ? exp2(bpl_fog_density() * -1.44269502f * length(camera_pos - i.world)) : 1.0f;
    return l.colour * shadow * fog * spba_light(s, normalize(camera_pos - i.world), l.pos, l.flags);
}

// :1362-2297, NOT oracle-checked (the oracle's clusters are empty).
float3 spba_punctual_lights(VSOut i, SpbActorSurface s, float lightshadow, uint gate, uint light_mask) {
    float3 sum = float3(0.0f, 0.0f, 0.0f);
    const float3 v = normalize(camera_pos - i.world);
    for (uint j = bpl_punctual_begin(); j < bpl_punctual_end(); ++j) {
        const RuntimeLight l = bpl_light(j);
        if (rt_masked_out(l, gate, light_mask << 16)) continue;
        float3 radiance, l_dir;
        const float occ = (l.flags & RT_PUNCTUAL_OCC) != 0u ? lightshadow : 1.0f;
        if (!rt_punctual_radiance(l, i.world, occ, camera_pos, bpl_fog_density(), radiance, l_dir)) continue;
        sum += radiance * spba_light(s, v, l_dir, l.flags);
    }
    return sum;
}

// :1120-3200: spd3_disc_radiance's terms on the actor surface, `emissive` (rim + emissive) added unlit.
float3 spba_radiance(VSOut i, SpbActorSurface s, float3 emissive) {
    const BplFrame f = bpl_frame(i);
    const float3 n = s.n;
    const float r2 = s.rough * s.rough;

    // :1166-1197, the AO pair at LIGHTUV against the reflection in the unnormalised (T, B, N) frame.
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

    // :1198-1250, the four k_irradiance taps and the shadow volumes.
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

    // :1251-1370, ComputeSHContribution's world axes, each flipped toward n, through the cloth-lerped specular.
    const float rg = max(r2, 0.25f);
    const float3 to_eye = camera_pos - i.world;
    const float3 v = to_eye * rsqrt(dot(to_eye, to_eye));
    float3 vol_spec = float3(0.0f, 0.0f, 0.0f);
    [unroll] for (uint a = 0u; a < 3u; ++a) {
        float3 l = float3(a == 0u ? 1.0f : 0.0f, a == 1u ? 1.0f : 0.0f, a == 2u ? 1.0f : 0.0f);
        if (dot(l, n) < 0.0f) l = -l;
        const float3 radiance = max(l.x * 0.488602996f * vx + t0 * 0.282094985f + l.y * 0.488602996f * vy +
                                    l.z * 0.488602996f * vz, 0.0f) * 3.14159274f;
        const float ndl = saturate(dot(l, n));
        if (!(ndl > 0.0f)) continue;
        vol_spec += radiance * (spba_specular(s, v, l, rg) * ndl);
    }
    float3 c = s.sg_weight * s.spec_occ * occ * bpl_world_ambient_spec() * vol_spec +
               s.albedo * 0.318309873f * (ao * s.cavity) * spv_world_ambient_irradiance() * lobe;

    // :1371-1420, the reflection probe at lod 8 x roughness through the analytic environment BRDF.
    if (1.0f - s.sg_weight > 0.0f && i.probe < bpl_probe_count()) {
        const float3 dir = probe_box_direction(bpl_probe_box(i.probe), i.world, r);
        const float3 cube = bpl_probe_sample(i.probe, dir, s.rough * 8.0f);
        const float ndv = saturate(dot(n, f.v));
        const float ndv2 = ndv * ndv;
        const float bias = saturate(s.rough * 0.0306613445f + -0.0454747751f + 0.0238299724f / (r2 * s.rough + 0.0272458177f + ndv2));
        const float scale = saturate(0.991086423f - r2 * 0.363848269f + s.rough * 0.412367702f * ndv2 - r2 * 0.758634388f * ndv - bias);
        c += cube * ((1.0f - s.sg_weight) * s.spec_occ * occ) * (s.f0 * scale + bias) * bpl_world_ambient_spec();
    }

    const uint mask = spd3_light_mask(i);
    c = bp_emissive(emissive) + c + spba_punctual_lights(i, s, shadows.y, RT_LIGHTS_STATIC, mask) +
        spba_dir_light(i, s, shadows.x, RT_LIGHTS_STATIC, mask);
    return bpl_perframe_fog(c, f.dist, i.world.y);
}

// :879-1050: the emissive map's glow (.r x intensity), talking (.g) and thruster (.b) terms, the hand glow, the
// eye tint, the scrolling emissive and the hit FX. `rim` is saturate(1 - V.N) on the vertex normal.
float3 spba_emissive(VSOut i, MaterialPass p, float2 scroll_uv, float rim) {
    const float4 em = bp_tex(p, 5u, i.uv);
    const float glow = em.r * spba_mp(p, 204u);
    const float thruster = em.b * spba_mp(p, 212u);
    const float3 tint = spba_mp3(p, 180u);
    const float t = shader_time;
    const float2 suv = float2(t * spba_mp(p, 452u) + spba_mp(p, 444u) * scroll_uv.x,
                              t * spba_mp(p, 456u) + spba_mp(p, 448u) * scroll_uv.y);
    const float3 c0 = spba_mp3(p, 464u);
    const float3 c1 = spba_mp3(p, 480u);
    if (asuint(spba_mp(p, 492u)) == 0u)
        return (bp_tex(p, 6u, suv).r * (c1 - c0) + c0) * glow + thruster * tint;

    const float talk = em.g * spba_mp(p, 208u);
    const float rim4 = rim * rim * (rim * rim);
    const float hand = i.vtxcol.z > 0.400000006f ? rim4 * spba_mp(p, 216u)
                     : (i.vtxcol.z > 0.100000001f ? rim4 * spba_mp(p, 220u) : 0.0f);
    const float3 eye_tint = (spba_mp3(p, 192u) - tint) * i.vtxcol.y + tint;
    float3 e;
    if (i.vtxcol.y == 0.0f)
        e = (bp_tex(p, 6u, suv).r * (c1 - c0) + c0) * glow + (talk + thruster + hand) * eye_tint;
    else
        e = (glow + talk + thruster + hand) * eye_tint;
    if (!(i.vtxcol.x > 0.0f)) return e;

    const float2 obj = i.world.xz;
    const float speed = spba_mp(p, 296u);
    const float2 flow = bp_tex(p, 7u, float2(speed * -8.74227766e-08f * t + obj.x * 5.0f, obj.y * 3.0f - t * speed)).rg;
    const float2 q = flow * spba_mp(p, 268u) + obj;
    const float shield_k = spba_mp(p, 316u);
    const float stun_k = spba_mp(p, 380u);
    float3 hit = float3(0.0f, 0.0f, 0.0f);
    if (shield_k > 0.0f)
        hit += shield_k * spba_mp3(p, 304u) *
               bp_tex(p, 8u, float2(q.x * 5.0f - 0.150000006f - t * 0.162694663f, t * 0.365418166f + spba_mp(p, 352u) + q.y * 3.0f)).rgb;
    if (stun_k > 0.0f)
        hit += stun_k * spba_mp3(p, 368u) * bp_tex(p, 9u, float2(t * 0.0406736657f + q.x * 5.0f, t * 0.0913545415f + q.y * 3.0f)).rgb;
    return hit * i.vtxcol.x + e;
}

// SV_Target0: the body rim (pow(rim, falloff) x intensity x tint) and the emissive over the lit surface; alpha 1.
float4 spba_body(VSOut i, MaterialPass p, float2 scroll_uv) {
    const SpbActorSurface s = spba_surface(i, p);
    const float3 to_eye = camera_pos - i.world;
    const float rim = saturate(1.0f - dot(to_eye / sqrt(dot(to_eye, to_eye)), i.normal * rsqrt(dot(i.normal, i.normal))));
    const float3 body_rim = exp2(log2(rim) * spba_mp(p, 244u)) * spba_mp(p, 240u) * spba_mp3(p, 228u);
    return float4(spba_radiance(i, s, body_rim + spba_emissive(i, p, scroll_uv, rim)), 1.0f);
}

#endif
