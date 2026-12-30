// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=359b2eaa5c12 fn=sp_359b2eaa5c12
// @slots 22,20,21
// @oracle set=04B65E832DE331D5 element=0 model=dynlit3 live=1
// G-LIT-DECAL-LM-VOL-REFL-2T (body c0ace23d04, combustion's dynamic meshes): brushed magnesium. 80c822dae49e's
// volume-lit skeleton (spd3_volume_radiance) with an anisotropic GGX: a flow map turns the vertex frame into the
// brush direction, the reflection ray leaves a normal bent 0.326 of the way across it, and every GGX lobe (the
// volume's three, the clustered lights', the directional light's) takes the anisotropic distribution with
// alpha_t = roughness^2 along the brush and alpha_b = lerp(roughness^2, 1, 0.326) across it
// (ps_04B65E832DE331D5_e000_359b2eaa5c12.ll). Surface (:786-842): the normal map on the vertex frame, albedo
// COLOR * 0.5, F0 lerp(COLOR * 0.5 * spc', spc', 0.85) with spc' = spc.rgb * (0.5015, 0.5284, 0.5332), specular.a
// 0.9, roughness 0.28, cavity and the metal factor 1. k 0 = aln_magnesium_a_tile_nml, 1 = aln_magnesium_a_tile_spc,
// 2 = aln_magnesium_a_tile_flw. COLOR is i.vtxcol (the dynamic VS's pow(COLOR0, 2.2) x the instance colour). The
// decal loop folds to 0 with the preview's empty clusters, as 89ef13630939's does (with decals the brush would
// still follow the flow map, but the decals' roughness would reach alpha_t / alpha_b). SV_Target1 (velocity) is
// not modelled.

// The brush: `t` the flow direction on the vertex frame before it is made orthogonal to the vertex normal (the
// distribution's tangent term reads it raw), `w` TANGENT.w for the bitangent's handedness.
struct Sp359bBrush {
    float3 t;
    float  w;
};

// :2246-2273 (the lobes; the lights' copies :2857-2884, :3345-3372, :4198-4225): 1 / (pi at ab (t.h^2 / at^2 +
// n.h^2 + b.h^2 / ab^2)^2), b = normalize(cross(n, t)) * w.
float sp_359b2eaa5c12_ggx(BplSurface s, Sp359bBrush brush, float r2, float3 h) {
    const float ndh = saturate(dot(s.n, h));
    const float ab = (1.0f - r2) * 0.326000005f + r2;
    const float3 c = cross(s.n, brush.t);
    const float3 b = c * brush.w * rsqrt(dot(c, c));
    const float th = dot(brush.t, h);
    const float bh = dot(b, h);
    const float q = th * th / (r2 * r2) + ndh * ndh + bh * bh / (ab * ab);
    return 1.0f / (q * q * (r2 * 3.14159274f * ab));
}

// bpl_light_brdf with the anisotropic distribution.
float3 sp_359b2eaa5c12_light_brdf(BplSurface s, Sp359bBrush brush, float3 v, float3 l, uint flags) {
    const float3 h = normalize(v + l);
    const float fp = bpl_pow5(saturate(dot(l, h)));
    const float3 f = (fp * (1.0f - s.spec) + s.spec) * saturate(dot(s.spec, float3(333.0f, 333.0f, 333.0f)));
    float3 c = float3(0.0f, 0.0f, 0.0f);
    if ((flags & RT_DIFFUSE) != 0u)
        c = s.albedo * 0.318309873f * (1.0f - (fp * (1.0f - s.spec_a) + s.spec_a) * saturate(s.spec_a * 1000.0f));
    if ((flags & RT_SPECULAR) != 0u) {
        const float r2 = max(s.rough, 0.00100000005f) * max(s.rough, 0.00100000005f);
        const float ndl = saturate(dot(s.n, l));
        const float ndv = saturate(dot(s.n, v));
        const float d = sp_359b2eaa5c12_ggx(s, brush, r2, h);
        const float k = (r2 * 0.5f + 0.5f) * (r2 * 0.5f + 0.5f);
        const float gl = 1.0f / (sqrt(ndl * ndl * (1.0f - k) + k) + ndl);
        const float gv = 1.0f / (sqrt(ndv * ndv * (1.0f - k) + k) + ndv);
        c += f * (gl * d * gv);
    }
    return c;
}

// spd3_dir_light's light, gates and shadow; bpl_dir_light_shade with the anisotropic BRDF. :3420-4262
float3 sp_359b2eaa5c12_dir_light(VSOut i, BplSurface s, Sp359bBrush brush, float dirshadow) {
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
    if (rt_masked_out(l, RT_LIGHTS_STATIC, spd3_light_mask(i) << 16)) return float3(0.0f, 0.0f, 0.0f);
    const bool cascades = ((l.flags & 0x100u) != 0u || unbaked) && shadowed;
    const float shadow = cascades ? sps_primary_cascade_shadow(i, dirshadow) : rt_unshadowed_primary(l, dirshadow);
    const float3 colour = l.colour * shadow;
    const float fog = (l.flags & RT_FOG) != 0u ? exp2(bpl_fog_density() * -1.44269502f * length(camera_pos - i.world)) : 1.0f;
    const float ndl = dot(l.pos, s.n);
    if (!(ndl > 0.0f)) return float3(0.0f, 0.0f, 0.0f);
    const float3 v = normalize(camera_pos - i.world);
    return colour * fog * (saturate(ndl) * sp_359b2eaa5c12_light_brdf(s, brush, v, l.pos, l.flags));
}

// spd3_punctual_lights with the anisotropic BRDF; NOT oracle-checked (the oracle's clusters are empty).
float3 sp_359b2eaa5c12_punctual_lights(VSOut i, BplSurface s, Sp359bBrush brush, float lightshadow) {
    float3 sum = float3(0.0f, 0.0f, 0.0f);
    const uint mask = spd3_light_mask(i) << 16;
    for (uint j = bpl_punctual_begin(); j < bpl_punctual_end(); ++j) {
        const RuntimeLight l = bpl_light(j);
        if (rt_masked_out(l, RT_LIGHTS_STATIC, mask)) continue;
        float3 radiance, l_dir;
        const float occ = (l.flags & RT_PUNCTUAL_OCC) != 0u ? lightshadow : 1.0f;
        if (!rt_punctual_radiance(l, i.world, occ, camera_pos, bpl_fog_density(), radiance, l_dir)) continue;
        const float ndl = dot(l_dir, s.n);
        if (ndl > 0.0f)
            sum += radiance * (saturate(ndl) * sp_359b2eaa5c12_light_brdf(s, brush, normalize(camera_pos - i.world), l_dir, l.flags));
    }
    return sum;
}

// spd3_volume_radiance's SV_Target0 with the brush: the reflection ray (the probe's direction and the AO pair's
// occlusion) leaves the bent normal, the volume lobes and the lights take the anisotropic GGX. :1176-4300
float3 sp_359b2eaa5c12_radiance(VSOut i, BplFrame f, BplSurface s, Sp359bBrush brush) {
    const float4 sg = bpl_sgopts();
    const float rough = max(s.rough, 0.00100000005f);
    const float r2 = rough * rough;

    // :1192-1246, the bent normal: the brush made orthogonal to the vertex normal, the normal across it facing the
    // eye, 0.326 of the way from the surface normal towards it.
    const float3 tn = brush.t - dot(brush.t, f.n0) * f.n0;
    const float3 t = tn * rsqrt(dot(tn, tn));
    const float3 across = cross(cross(-f.v, t), t);
    const float3 bent = (across * rsqrt(dot(across, across)) - s.n) * 0.326000005f + s.n;
    const float3 r = -f.v - 2.0f * dot(-f.v, bent) * bent;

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
    const float ao = saturate(base) * s.cavity;

    const float cutoff = saturate(sg.x - sg.y);
    const float sg_weight = (rough < sg.x && rough > cutoff) ? 1.0f - (sg.x - rough) / sg.y : (rough > cutoff ? 1.0f : 0.0f);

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

    const float3 dirs[3] = { float3(-0.408248276f, -0.707106769f, 0.577350259f),
                             float3(-0.408248276f, 0.707106769f, 0.577350259f),
                             float3(0.816496611f, 0.0f, 0.577350259f) };
    const float k = (r2 * 0.5f + 0.5f) * (r2 * 0.5f + 0.5f);
    const float3 to_eye = camera_pos - i.world;
    const float3 v = to_eye * rsqrt(dot(to_eye, to_eye));
    const float ndv = saturate(dot(s.n, v));
    const float gv = 1.0f / (sqrt(ndv * ndv * (1.0f - k) + k) + ndv);
    const float spec_gate = saturate(dot(s.spec, float3(333.0f, 333.0f, 333.0f)));
    float3 vol_spec = float3(0.0f, 0.0f, 0.0f);
    [unroll] for (uint d = 0u; d < 3u; ++d) {
        const float3 l = mad(dirs[d].z, f.n0, mad(dirs[d].y, f.b, dirs[d].x * f.t));
        const float3 c1 = l * 0.488602519f;
        const float3 radiance = max(c1.x * vx + t0 * 0.282094806f + c1.y * vy + c1.z * vz, 0.0f) * 3.14159274f;
        const float ndl = dot(l, s.n);
        if (!(ndl > 0.0f)) continue;
        const float3 h = normalize(v + l);
        const float3 fr = bpl_pow5(saturate(dot(l, h))) * (1.0f - s.spec) + s.spec;
        const float dist = sp_359b2eaa5c12_ggx(s, brush, r2, h);
        const float sl = saturate(ndl);
        const float gl = 1.0f / (sqrt(sl * sl * (1.0f - k) + k) + sl);
        vol_spec += radiance * (fr * spec_gate * sl * (gl * dist * gv));
    }

    float3 probe = float3(0.0f, 0.0f, 0.0f);
    if (sg_weight < 1.0f && i.probe < bpl_probe_count()) {
        const float q = sqrt(saturate(s.rough * s.rough - 0.00999999978f));
        const float3 dir = probe_box_direction(bpl_probe_box(i.probe), i.world, r);
        const float3 cube = bpl_probe_sample(i.probe, dir, q * 8.0f);
        const float3 fp = saturate(bpl_pow5(saturate(dot(s.n, f.v))) * (1.0f - s.spec) / ((saturate(q) + 0.00100000005f) * 2.0f + 1.0f) + s.spec);
        probe = occ * s.metal_keep * (1.0f - sg_weight) * cube * fp * spec_gate * bpl_world_ambient_spec();
    }

    const float3 lights = sp_359b2eaa5c12_punctual_lights(i, s, brush, shadows.y) + sp_359b2eaa5c12_dir_light(i, s, brush, shadows.x);
    const float3 diffuse = s.metal_keep * (1.0f - s.spec_a) * s.albedo * ao * e * spv_world_ambient_irradiance();
    const float3 c = probe + lights + (diffuse + vol_spec * sg_weight) * spv_ggx_irradiance_intensity();
    return max(bpl_perframe_fog(c, f.dist, i.world.y), 0.0f);
}

float4 sp_359b2eaa5c12(VSOut i, MaterialPass p) {
    const BplFrame f = bpl_frame(i);
    const float3 n = bpl_mapped_normal(f, bp_tex(p, 0u, i.uv).rg);
    const float3 spc = bp_tex(p, 1u, i.uv).rgb * float3(0.501523554f, 0.528369188f, 0.533193767f);
    const float3 flow_map = bp_tex(p, 2u, i.uv).rgb * 2.0f - 1.0f;
    const float3 flow0 = flow_map * rsqrt(dot(flow_map, flow_map));
    const float3 flow = flow0 * rsqrt(dot(flow0, flow0));
    const float3 colour = i.vtxcol * 0.5f;

    // :1182-1191, the flow on the vertex frame (the stock's rotation by 0 rad left in: x' = mad(y, -sin 0, x)).
    Sp359bBrush brush;
    brush.t = mad(flow.z, f.n0, mad(flow.y, f.b, mad(flow.y, -0.0f, flow.x) * f.t));
    brush.w = i.tangent.w;

    BplSurface s;
    s.albedo = colour;
    s.spec = (spc - colour * spc) * 0.850000024f + colour * spc;
    s.spec_a = 0.899999976f;
    s.rough = 0.280000001f;
    s.cavity = 1.0f;
    s.metal_keep = 1.0f;
    s.n = n;
    return float4(sp_359b2eaa5c12_radiance(i, f, s, brush), 1.0f);
}
