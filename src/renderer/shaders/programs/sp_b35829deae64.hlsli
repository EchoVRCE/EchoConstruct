// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=b35829deae64 fn=sp_b35829deae64
// @slots 15,16,17,18,19
// @param 4 0 layer2_emissive_intensity
// @param 8 0 layer3_emissive_tint_color
// @param 9 1 layer3_emissive_tint_color
// @param 10 2 layer3_emissive_tint_color
// @param 11 3 layer3_emissive_tint_color
// @param 12 0 layer2_emissive_tint_color
// @param 13 1 layer2_emissive_tint_color
// @param 14 2 layer2_emissive_tint_color
// @param 15 3 layer2_emissive_tint_color
// @param 20 0 layer0_specular_tint_color
// @param 21 1 layer0_specular_tint_color
// @param 22 2 layer0_specular_tint_color
// @param 24 0 layer0_emissive_tint_color
// @param 25 1 layer0_emissive_tint_color
// @param 26 2 layer0_emissive_tint_color
// @param 27 3 layer0_emissive_tint_color
// @oracle set=FF7E2EC48D65C0DF element=0 model=volume live=1
// G-LIT-VOL-REFL-EXPO-MP-1T body 4a9c7f853c, the combat cover barrier tile. k 0 = the tile
// normal (SGShaderInputs dword 15), 1 = the detail flow map (16), 2 = the detail emissive (17), 3 = the base emissive
// (18), 4 = the blend mask (19).
// The three volume lobes (t, b, n0 weights) of 4a9c7f853c, its loop phi and @dirs tables (-0.408248276 is the
// float 0xBFDA20BD60000000 of both lobes 0 and 1).
static const float3 kW06lLobes[3] = { float3(-0.408248276f, -0.707106769f, 0.577350259f),
                                      float3(-0.408248276f, 0.707106769f, 0.577350259f),
                                      float3(0.816496611f, 0.0f, 0.577350259f) };

// Body 4a9c7f853c, G-LIT-VOL-REFL-EXPO-MP-1T (ps_FF7E2EC48D65C0DF_e000_b35829deae64.ll:532-1445): the combat cover
// barrier tile, a dynamic mesh with no diffuse term. Normal map (k 0) whose z is raised by the layer weights
// w0 = sat(BLEND.x) sat(mask.r) (k 4), sat(BLEND.y), sat(BLEND.z). Three exposure-divided emissive layers: the base
// map (k 3) x COLOR x 0.1 x layer0 tint, faded in over 0.2-2 m and out over 4-12 m; the detail map (k 2, at the
// flow-displaced uv (k 1 at uv / 4) scaled (1/4, 1/2), scrolling 0.05 t) x layer2 tint x intensity, in 0.05-1 m, out
// 15-50 m, weighed by sat(BLEND.y); layer3 tint x 0.4, in 0.5-2 m, out 40-100 m, by sat(BLEND.z). Tints are sRGB.
// Specular, roughness 0.184 + 0.44721 w0 and F0 0.2327 x layer0 specular tint: the irradiance volume's SH along three
// lobes on the vertex frame through GGX (its SG share, x k_ggx_irradiance_intensity) plus the box-projected probe (the
// rest), both x S = 1 + w0 + sat(BLEND.y) + sat(BLEND.z), the probe twice (as the stock does). No fog.
// alpha = COLOR.a sat(base.a^2.2 tint0.a^2.2) + sat(BLEND.y) sat(detail.a^2.2 tint2.a^2.2) + sat(BLEND.z) tint3.a^2.2,
// discarded at <= 1e-4 (fcmp ugt). [I] the exposure is k_exposure (auto exposure off, as in the preview).
float4 sp_b35829deae64(VSOut i, MaterialPass p) {
    const BplFrame f = bpl_frame(i);
    const float2 flow = bp_tex(p, 1u, i.uv * 0.25f).rg;
    const float2 uv2 = i.uv - 0.509760022f + flow * 1.01952004f;
    const float2 nxy = bpl_unpack_xy(bp_tex(p, 0u, i.uv).rg);
    const float w0 = saturate(i.blend.x) * saturate(bp_tex(p, 4u, i.uv).x);
    const float wy = saturate(i.blend.y);
    const float wz = saturate(i.blend.z);
    const float nz = w0 + bpl_unpack_z(nxy) + wy + wz;
    const float3 nm = nxy.x * f.t + nxy.y * f.b + nz * f.n0;
    BplSurface s;
    s.n = nm * rsqrt(dot(nm, nm));
    s.rough = w0 * 0.447210014f + 0.184f;
    s.metal_keep = 1.0f + w0 + wy + wz;
    s.spec = bpl_pow22(float3(bp_matparam(p, 80u), bp_matparam(p, 84u), bp_matparam(p, 88u))) * 0.232700005f;
    s.albedo = float3(0.0f, 0.0f, 0.0f);
    s.spec_a = 0.0f;
    s.cavity = 1.0f;

    const float4 base = bp_tex(p, 3u, i.uv);
    const float4 det = bp_tex(p, 2u, float2(uv2.x * 0.25f + shader_time * 0.0500000007f, uv2.y * 0.5f - shader_time * 2.1855695e-09f));
    const float4 tint0 = float4(bp_matparam(p, 96u), bp_matparam(p, 100u), bp_matparam(p, 104u), bp_matparam(p, 108u));
    const float4 tint2 = float4(bp_matparam(p, 48u), bp_matparam(p, 52u), bp_matparam(p, 56u), bp_matparam(p, 60u));
    const float4 tint3 = float4(bp_matparam(p, 32u), bp_matparam(p, 36u), bp_matparam(p, 40u), bp_matparam(p, 44u));
    const float fade0 = (1.0f - saturate((f.dist - 4.0f) * 0.125f)) * saturate((f.dist - 0.200000003f) * 0.555555582f);
    const float fade2 = (1.0f - saturate((f.dist - 15.0f) * 0.0285714287f)) * saturate((f.dist - 0.0500000007f) * 1.05263162f);
    const float fade3 = (1.0f - saturate((f.dist - 40.0f) * 0.0166666675f)) * saturate((f.dist - 0.5f) * 0.666666687f);
    const float3 emi0 = i.vtxcol * 0.100000001f * base.rgb * bpl_pow22(tint0.rgb) * fade0;
    const float3 emi2 = bp_matparam(p, 16u) * det.rgb * bpl_pow22(tint2.rgb) * fade2 * wy;
    const float3 emi3 = bpl_pow22(tint3.rgb) * 0.400000006f * fade3 * wz;
    const float a0 = saturate(i.vtxalpha * exp2(log2(saturate(base.a)) * 2.20000005f) * bpl_pow22(tint0.a));
    const float a2 = saturate(bpl_pow22(det.a) * bpl_pow22(tint2.a));
    const float alpha = wy * a2 + a0 + wz * saturate(bpl_pow22(tint3.a));
    if (alpha <= 9.99999975e-05f) discard;

    const float4 sg = bpl_sgopts();
    const float rough = max(s.rough, 0.00100000005f);
    const float cutoff = saturate(sg.x - sg.y);
    const float w_spec = (rough < sg.x && rough > cutoff) ? 1.0f - (sg.x - rough) / sg.y : (rough > cutoff ? 1.0f : 0.0f);

    const float3 uvw = spv_volume(i).uvw;
    const float3 t0 = spv_volume_tex(i, 0u, uvw).rgb;
    const float3 vy = spv_volume_tex(i, 1u, uvw).rgb * 2.0f - 1.0f;
    const float3 vz = spv_volume_tex(i, 2u, uvw).rgb * 2.0f - 1.0f;
    const float3 vx = spv_volume_tex(i, 3u, uvw).rgb * 2.0f - 1.0f;
    const float3 to_eye0 = camera_pos - i.world;
    const float3 v0 = to_eye0 * rsqrt(dot(to_eye0, to_eye0));
    const float r2 = rough * rough;
    const float a2g = r2 * r2;
    const float k = (r2 * 0.5f + 0.5f) * (r2 * 0.5f + 0.5f);
    const float spec_gate = saturate(dot(s.spec, float3(333.0f, 333.0f, 333.0f)));
    float3 spec = float3(0.0f, 0.0f, 0.0f);
    [unroll] for (uint d = 0u; d < 3u; ++d) {
        const float3 l = mad(kW06lLobes[d].z, f.n0, mad(kW06lLobes[d].y, f.b, kW06lLobes[d].x * f.t));
        const float3 c1 = l * 0.488602996f;
        const float3 radiance = max(((c1.y * vy + c1.x * vx + c1.z * vz) * 2.0f + 0.282094985f) * t0, 0.0f) * 3.14159274f;
        const float ndl = dot(l, s.n);
        if (!(ndl > 0.0f)) continue;
        const float3 h = normalize(v0 + l);
        const float3 fr = bpl_pow5(saturate(dot(l, h))) * (1.0f - s.spec) + s.spec;
        const float ndh = saturate(dot(s.n, h));
        const float t = ndh * ndh * (a2g - 1.0f) + 1.0f;
        const float dist = a2g / (t * t * 3.14159274f);
        const float sl = saturate(ndl);
        const float gl = 1.0f / (sqrt(sl * sl * (1.0f - k) + k) + sl);
        const float nv = saturate(dot(s.n, v0));
        const float gv = 1.0f / (sqrt(nv * nv * (1.0f - k) + k) + nv);
        spec += radiance * (fr * spec_gate * sl * (gl * dist * gv));
    }
    const float3 probe = bpl_probe(i, f, s, 1.0f, w_spec);
    const float3 lit = (probe + spec * (spv_ggx_irradiance_intensity() * w_spec)) * s.metal_keep;
    return bpu_out(bp_emissive((emi2 + emi0 + emi3) * bp_inv_exposure()) + lit, alpha);
}
