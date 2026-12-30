// NOTICE: parts of this file are adapted from, or describe, Echo VR's shaders, solely for interoperability (an
// accurate material preview). They are not original EchoConstruct work and this file is excluded from
// EchoConstruct's MIT licence. All rights belong to their respective owners (Echo VR's developer and publisher); no
// ownership is claimed, EchoConstruct is not affiliated with or endorsed by them, and the adapted parts will be
// removed on a rights holder's request. See NOTICE and LICENSE.
// Dyson's unlit class -1 backdrop PSs (element 0), one bp_<shaderset> each, from the stock DXIL
// r6r3/ps_<shaderset>_e000_<hash>.ll. Each returns SV_Target0; the stock's SV_Target1 = (1, 1, 1, 1) is not modelled.
// Beyond bp_tex, bp_inv_exposure, bp_perframe (perframecb 16-byte register `row`), camera_pos and shader_time,
// two programs read helpers the includer must declare:
//   float bp_matparam(MaterialPass p, uint byte_offset);   // matparamcb_decl (cb7) float at byte_offset
//   float bp_fog_ramp(float u, float slice);              // gTex2DArrayFloatTable[SGShaderInputs.k_fog_ramp_idx]
//                                                          //   .SampleLevel(k_linear_clamp_sampler, float3(u, 0, slice), 0).x

// Saturate, Log, * 2.2, Exp: the stock's sRGB-alpha curve.
float bpu_pow22(float x) { return exp2(log2(saturate(x)) * 2.20000005f); }
// Exp(Log(0) * 2.2): a layer the stock multiplies by a zero-weight curve.
float bpu_pow22_zero() { return exp2(log2(0.0f) * 2.20000005f); }
// FMax(FMax(rgb, 0), 0), FMin 11000; FMax(alpha, 0).
float4 bpu_out(float3 rgb, float a) { return float4(min(max(max(rgb, 0.0f), 0.0f), 11000.0f), max(a, 0.0f)); }

// Logo decal: emi(uv * (0.35, 1.4)).rgb * k, alpha = sat(emi.a^2.2). k 0 = emi.
float4 bpu_logo(VSOut i, MaterialPass p, float k) {
    const float4 e = bp_tex(p, 0u, float2(i.uv.x * 0.350000024f, i.uv.y * 1.39999998f));
    return bpu_out(bp_emissive(e.rgb * k), saturate(bpu_pow22(e.a)));
}

// ps_9E25CFA6134CFE4D_e000_d1c5fcc29ad8.ll:120-162
float4 bp_9E25CFA6134CFE4D(VSOut i, MaterialPass p) { return bpu_logo(i, p, 0.255698949f); }
// ps_A8E1D210B2E67B63_e000_2cab783a5852.ll:120-162
float4 bp_A8E1D210B2E67B63(VSOut i, MaterialPass p) { return bpu_logo(i, p, 0.5f); }

// Wall splash decal: (COLOR.rgb * k) * ems.rgb, alpha = sat((COLOR.a * clr.a^2.2) * ems.a^2.2). k 0 = clr, 1 = ems.
float4 bpu_splash(VSOut i, MaterialPass p, float3 k) {
    const float clr_a = bp_tex(p, 0u, i.uv).a;
    const float4 ems = bp_tex(p, 1u, i.uv);
    return bpu_out(bp_emissive((i.vtxcol * k) * ems.rgb), saturate((i.vtxalpha * bpu_pow22(clr_a)) * bpu_pow22(ems.a)));
}

// ps_34255E681794C9FB_e000_a138e32766b4.ll:125-184
float4 bp_34255E681794C9FB(VSOut i, MaterialPass p) { return bpu_splash(i, p, float3(0.212952361f, 0.273996472f, 0.302741796f)); }
// ps_851EBAE2CDC42803_e000_4dbcbc49b1dd.ll:125-184
float4 bp_851EBAE2CDC42803(VSOut i, MaterialPass p) { return bpu_splash(i, p, float3(0.5f, 0.5f, 0.5f)); }
// ps_DE0439EBB0CBA693_e000_5961a0477dd5.ll:125-184
float4 bp_DE0439EBB0CBA693(VSOut i, MaterialPass p) { return bpu_splash(i, p, float3(0.5f, 0.364959717f, 0.306032807f)); }

// Exposure-divided decal: (emi.rgb * k) * (1 / exp2(E)), blue then * bz; alpha = sat(emi.a^2.2). k 0 = emi.
// A stock channel with no constant is k = 1 (x * 1 is exact); bz = 1 unless the stock zeroes blue.
float4 bpu_exposure(VSOut i, MaterialPass p, float3 k, float bz) {
    const float4 e = bp_tex(p, 0u, i.uv);
    const float inv = bp_inv_exposure();
    float3 rgb = (e.rgb * k) * inv;
    rgb.b = rgb.b * bz;
    return bpu_out(bp_emissive(rgb), saturate(bpu_pow22(e.a)));
}


// ps_358499A509D6E0ED_e000_22f8ddae7293.ll:402-461 (blue: inv * emi.b)
float4 bp_358499A509D6E0ED(VSOut i, MaterialPass p) { return bpu_exposure(i, p, float3(0.063815102f, 0.69408083f, 1.0f), 1.0f); }
// ps_2BFC98C6DC931705_e000_117ddefe4a9a.ll:402-462
float4 bp_2BFC98C6DC931705(VSOut i, MaterialPass p) { return bpu_exposure(i, p, float3(0.031907551f, 0.347040415f, 0.5f), 1.0f); }
// ps_046974A315AF7E47_e000_821ab1615eb3.ll:402-462
float4 bp_046974A315AF7E47(VSOut i, MaterialPass p) { return bpu_exposure(i, p, float3(0.5f, 0.129513428f, 0.113568299f), 1.0f); }
// ps_DBEC92D194B8E593_e000_ae353e6e85ad.ll:402-462
float4 bp_DBEC92D194B8E593(VSOut i, MaterialPass p) { return bpu_exposure(i, p, float3(0.0500000007f, 0.0364959724f, 0.0306032803f), 1.0f); }
// ps_8F03CE0630A44F41_e000_4fcbd03754c8.ll:402-462
float4 bp_8F03CE0630A44F41(VSOut i, MaterialPass p) { return bpu_exposure(i, p, float3(0.127457961f, 0.0958369747f, 0.112620689f), 1.0f); }
// ps_411DA8E6BF97529D_e000_f8c6c6809256.ll:402-462
float4 bp_411DA8E6BF97529D(VSOut i, MaterialPass p) { return bpu_exposure(i, p, float3(0.0425904728f, 0.054799296f, 0.0605483614f), 1.0f); }
// ps_3A191A722A2D1ED1_e000_eb65e7a3c44c.ll:402-462
float4 bp_3A191A722A2D1ED1(VSOut i, MaterialPass p) { return bpu_exposure(i, p, float3(0.150000006f, 0.150000006f, 0.150000006f), 1.0f); }
// ps_E7E68A6D143F140D_e000_1cdbe36958eb.ll:402-464 (red: inv * emi.r; blue: (inv * emi.b) * pow(0, 2.2))
float4 bp_E7E68A6D143F140D(VSOut i, MaterialPass p) { return bpu_exposure(i, p, float3(1.0f, 0.186988786f, 1.0f), bpu_pow22_zero()); }
// ps_21C7EEDCC6E5F935_e000_45d408f0b97f.ll:402-466 (blue: ((emi.b * 0.5) * inv) * pow(0, 2.2))
float4 bp_21C7EEDCC6E5F935(VSOut i, MaterialPass p) { return bpu_exposure(i, p, float3(0.5f, 0.0934943929f, 0.5f), bpu_pow22_zero()); }

// ps_592BE1D9E465AA27_e000_44cee5c83e2b.ll:356-475. Flipbook ring: 126-frame ping-pong over an 8x8 atlas at
// k_time0_x * 4 + 8, u offset from matparamcb; rgb lerps two constants by sat(BLEND.x). k 0 = horizon_mp, 1 = invisible tile.
float bpu_flipbook_ring(VSOut i, MaterialPass p, float t) {
    const float f0 = floor(t);
    const float f1 = f0 + 1.0f;
    const float a0 = fmod(f0, 63.0f);
    const float a1 = fmod(f1, 63.0f);
    const float c0 = (a0 + 0.00100000005f) + (a0 * -0.0317460336f + 1.0f) * (fmod(f0, 126.0f) - a0);
    const float c1 = (a1 + 0.00100000005f) + (a1 * -0.0317460336f + 1.0f) * (fmod(f1, 126.0f) - a1);
    const float2 uv0 = (float2(floor(fmod(c0, 8.0f)), floor(c0 * 0.125f)) + i.uv) * 0.125f;
    const float2 uv1 = (float2(floor(fmod(c1, 8.0f)), floor(c1 * 0.125f)) + i.uv) * 0.125f;
    const float uoffset = bp_matparam(p, 0u);   // matparamcb.layer0_albedo_map_uoffset
    const float s0 = bp_tex(p, 0u, float2(uoffset + uv0.x, uv0.y)).a;
    const float s1 = bp_tex(p, 0u, float2(uoffset + uv1.x, uv1.y)).a;
    return (s1 - s0) * frac(t) + s0;
}

float4 bp_592BE1D9E465AA27(VSOut i, MaterialPass p) {
    const float flip = bpu_flipbook_ring(i, p, shader_time * 4.0f + 8.0f);
    const float tile = bp_tex(p, 1u, i.uv).a;
    const float g = saturate(bpu_pow22(flip));
    const float z = bpu_pow22_zero();
    const float h = saturate(bpu_pow22(tile) * z);
    const float w = saturate(i.blend.x);
    const float m = 1.0f - w;
    const float3 rgb = float3(m * 0.659224033f + w * 1.5f,
                              m * 0.121985897f + (z * 1.5f) * w,
                              m * 0.173438698f + w * 0.148034155f);
    const float a = m * g + w * h;
    if (a <= 9.99999975e-05f) discard;   // fcmp ugt: NaN keeps the pixel
    return bpu_out(rgb, a);
}

// The same ring with the BLEND side unlit (ps_24EAB6D4AAA50733_e000_351f1639bf45.ll:364-469): rgb = (1 - w) x tint,
// both alphas saturated before the 2.2 power.
float4 bpu_flipbook_ring_tinted(VSOut i, MaterialPass p, float t, float3 tint) {
    const float flip = bpu_flipbook_ring(i, p, t);
    const float g = saturate(bpu_pow22(saturate(flip)));
    const float h = saturate(bpu_pow22(saturate(bp_tex(p, 1u, i.uv).a)) * bpu_pow22_zero());
    const float w = saturate(i.blend.x);
    const float m = 1.0f - w;
    const float a = m * g + w * h;
    if (a <= 9.99999975e-05f) discard;   // fcmp ugt: NaN keeps the pixel
    return bpu_out(m * tint, a);
}

// The perframecb fog: k_fog_color/depth/low/hi, fog ramp slices 0 = depth, 1 = height.
float3 bpu_perframe_fog(float3 c, float dist, float world_y) {
    const float4 fog_color = bp_perframe(11u);   // k_fog_color     @176
    const float4 fog_depth = bp_perframe(12u);   // k_fog_depth     @192
    const float4 fog_low = bp_perframe(13u);     // k_fog_low_color @208
    const float4 fog_hi = bp_perframe(14u);      // k_fog_hi_color  @224
    const float fd = bp_fog_ramp(saturate((dist - fog_depth.x) / (fog_depth.y - fog_depth.x)) * 0.99609375f + 0.001953125f, 0.0f);
    const float fh = bp_fog_ramp(saturate((world_y - fog_depth.z) / (fog_depth.w - fog_depth.z)) * 0.99609375f + 0.001953125f, 1.0f);
    const float4 fc = fh * (fog_hi - fog_low) + fog_low;
    const float fw = (fd * fog_color.w) * fc.w;
    return fw * (fc.rgb * fog_color.rgb - c) + c;
}

// Scrolling handrail: two samples of emi at (u - t, 4v - t * 4.37e-8); emi.rgb * k0 faded past 8 m, plus
// emi.rgb * k1 * a Fresnel-like rim faded past 4 m; then perframecb fog (k_fog_color/depth/low/hi, fog ramp
// slices 0 = depth, 1 = height). alpha = sat(emi.a^2.2). k 0 = emi.
float4 bpu_handrail(VSOut i, MaterialPass p, float3 k0, float3 k1) {
    const float3 d = camera_pos - i.world;   // perviewcb k_eye_position[EYEIDX != 0].xyz - POSITIONWS
    const float dist = sqrt((d.x * d.x + d.y * d.y) + d.z * d.z);
    const float3 v = d / dist;
    const float3 n = rsqrt(dot(i.normal, i.normal)) * i.normal;
    const float2 at = float2(i.uv.x - shader_time, i.uv.y * 4.0f - shader_time * 4.37113883e-08f);
    const float4 s0 = bp_tex(p, 0u, at);
    const float3 s1 = bp_tex(p, 0u, at).rgb;
    const float3 base = (s0.rgb * k0) * (1.0f - saturate((dist + -8.0f) * 0.142857149f));
    const float rim = min(max(exp2(log2(abs((1.0f - dot(v, n)) * 0.312000006f)) * 1.46800005f), 0.0f), 1.0f);
    const float q = (1.0f - saturate((dist + -4.0f) * 0.25f)) * rim;
    const float a = saturate(bpu_pow22(s0.a));
    const float3 c = (s1 * k1) * q + base;
    return bpu_out(bpu_perframe_fog(c, dist, i.world.y), a);
}

// ps_C38805FEE5795E2F_e000_d3c833dbf96a.ll:398-582
float4 bp_C38805FEE5795E2F(VSOut i, MaterialPass p) {
    return bpu_handrail(i, p, float3(0.200000003f, 0.0409421101f, 0.00286210212f), float3(15.0f, 2.08533525f, 0.12559554f));
}
// ps_9F2417F07599F28D_e000_163b93583f48.ll:398-582
float4 bp_9F2417F07599F28D(VSOut i, MaterialPass p) {
    return bpu_handrail(i, p, float3(0.000337383652f, 0.0830295607f, 0.200000003f), float3(0.0823551863f, 7.75117636f, 10.6244688f));
}
