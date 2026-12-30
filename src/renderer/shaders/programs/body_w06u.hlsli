// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// The unlit dynamic-mesh bodies of packet W06 (model unlit): included by their modules. Every UV they read is UV1;
// [I] the preview has one UV set and TEXCOORD1 aliases TEXCOORD0 on 3,769 / 3,879 corpus mesh rows
// (mesh_encoder.cpp), so they sample at i.uv. Target 1 (velocity) is not modelled.
#ifndef SPB_W06U
#define SPB_W06U

// Body e0c0e14709 (G-LIT-EXPO-2T, ps_371E0F64EE539835_e000_1ec0b6d99126.ll:1-51): an emissive decal divided by the
// exposure. rgb = emi.rgb * k / exp2(exposure), alpha = sat(sat(emi.a)^2.2). k 0 = the emissive map. Its eight
// variants differ only in k.
float4 spb_w06u_emissive_expo(VSOut i, MaterialPass p, float3 k) {
    const float4 e = bp_tex(p, 0u, i.uv);
    return bpu_out(bp_emissive(e.rgb * k * bp_inv_exposure()), saturate(bpu_pow22(e.a)));
}

// Body ea874e2296 (G-UNLIT-2T, ps_AE6755ACB66A2A23_e000_4aada7e8a656.ll:1-50): a splash decal. rgb = COLOR.rgb * k
// * ems.rgb, alpha = sat(COLOR.a * sat(clr.a)^2.2 * sat(ems.a)^2.2). k 0 = the emissive (ems), k 1 = the colour map,
// read for its alpha only. The variants differ only in k.
float4 spb_w06u_splash(VSOut i, MaterialPass p, float3 k) {
    const float4 ems = bp_tex(p, 0u, i.uv);
    const float clr_a = bp_tex(p, 1u, i.uv).a;
    const float a = saturate((i.vtxalpha * bpu_pow22(clr_a)) * bpu_pow22(ems.a));
    return bpu_out(bp_emissive((i.vtxcol * k) * ems.rgb), a);
}

// Body becaac6fcd (G-UNLIT-MP-2T, ps_17DB499AE07D9DAD_e000_1e576e185c3d.ll:1-102): the catapult strip arrows. The
// mask (uv.y + layer0_emissive_map_voffset) is tinted by COLOR.rgb * (1, tex_k) and layer0_emissive_intensity; a
// view rim clamp(|(1 - dot(v, n)) * rim_scale| ^ rim_pow, 0, 1) of colour rim_col is added; both fade out over
// 10-15 m from the eye. alpha = sat(COLOR.a^2 * sat(mask.a)^2.2). k 0 = the arrow mask.
float4 spb_w06u_arrow_rim(VSOut i, MaterialPass p, float2 tex_k, float rim_scale, float rim_pow, float3 rim_col) {
    const float3 to_eye = camera_pos - i.world;
    const float d = sqrt(to_eye.x * to_eye.x + to_eye.y * to_eye.y + to_eye.z * to_eye.z);
    const float3 v = to_eye / d;
    const float3 n = i.normal * rsqrt(dot(i.normal, i.normal));
    const float4 m = bp_tex(p, 0u, float2(i.uv.x, bp_matparam(p, 0u) + i.uv.y));
    const float intensity = bp_matparam(p, 4u);
    const float fade = 1.0f - saturate((d - 10.0f) * 0.200000003f);
    const float rim = min(max(exp2(log2(abs((1.0f - dot(v, n)) * rim_scale)) * rim_pow), 0.0f), 1.0f);
    const float rim_fade = fade * rim;
    const float3 emi = bp_emissive(float3((m.r * i.vtxcol.r) * intensity, ((i.vtxcol.g * tex_k.x) * m.g) * intensity * fade,
                                          ((i.vtxcol.b * tex_k.y) * m.b) * intensity * fade));
    const float3 col = float3(fade * (rim * rim_col.r + emi.r), rim_fade * rim_col.g + emi.g, rim_fade * rim_col.b + emi.b);
    return bpu_out(col, saturate((i.vtxalpha * i.vtxalpha) * bpu_pow22(m.a)));
}

// The same arrow with a per-channel mask tint `tex_k` (COLOR.rgb * tex_k * mask.rgb), every channel's emissive faded
// and added to the faded rim (ps_767C900F080E6517_e000_2bdcca402f94.ll:52-92).
float4 spb_w06u_arrow_rim_k3(VSOut i, MaterialPass p, float3 tex_k, float rim_scale, float rim_pow, float3 rim_col) {
    const float3 to_eye = camera_pos - i.world;
    const float d = sqrt(to_eye.x * to_eye.x + to_eye.y * to_eye.y + to_eye.z * to_eye.z);
    const float3 v = to_eye / d;
    const float3 n = i.normal * rsqrt(dot(i.normal, i.normal));
    const float4 m = bp_tex(p, 0u, float2(i.uv.x, bp_matparam(p, 0u) + i.uv.y));
    const float intensity = bp_matparam(p, 4u);
    const float fade = 1.0f - saturate((d - 10.0f) * 0.200000003f);
    const float rim = min(max(exp2(log2(abs((1.0f - dot(v, n)) * rim_scale)) * rim_pow), 0.0f), 1.0f);
    const float3 emi = bp_emissive(((i.vtxcol.rgb * tex_k) * m.rgb) * intensity * fade);
    return bpu_out((fade * rim) * rim_col + emi, saturate((i.vtxalpha * i.vtxalpha) * bpu_pow22(m.a)));
}

// Body of 61fb3a545d89 (ps_D5E91BF4EE6269C3_e000_61fb3a545d89.ll:139-196): rgb = k 0 x COLOR.rgb x
// layer0_emissive_intensity (dword 1), a = sat(COLOR.a x sat(k 0 .a)^2.2 x sat(k_alpha)^2.2) (k_alpha dword 0),
// discarded at <= 1e-4.
float4 spb_w06u_alpha_tinted(VSOut i, MaterialPass p) {
    const float4 tex = bp_tex(p, 0u, i.uv);
    const float a = saturate((i.vtxalpha * bpu_pow22(tex.a)) * bpu_pow22(bp_matparam(p, 0u)));
    if (a <= 1.0e-4f) {
        discard;
    }
    return bpu_out(bp_emissive(tex.rgb * i.vtxcol * bp_matparam(p, 4u)), a);
}

// Body of f769a72229d7 (ps_302FE5FB3341D111_e000_f769a72229d7.ll:138-185): a grey view rim, rgb =
// clamp(|1 - dot(v, n)|^1, 0, 1), alpha 1. No map, no material constant.
float4 spb_w06u_view_rim(VSOut i) {
    const float3 d = camera_pos - i.world;
    const float3 v = d / sqrt(dot(d, d));
    const float3 n = i.normal * rsqrt(dot(i.normal, i.normal));
    const float rim = min(max(exp2(log2(abs(1.0f - dot(v, n)))), 0.0f), 1.0f);
    return bpu_out(rim.xxx, 1.0f);
}

// Body of f0df75fcb035 (ps_8925356D72DA185F_e000_f0df75fcb035.ll:358-424): a 78-frame flipbook over a 6 x 13 atlas
// at k_time0 x 15 + layer0_flipbook_offset (dword 0), the two frames' alphas lerped by the frame fraction; alpha =
// sat(sat(that)^2.2), discarded at <= 1e-4; rgb a constant.
float4 spb_w06u_flipbook78(VSOut i, MaterialPass p, float3 rgb) {
    const float t = shader_time * 15.0f + bp_matparam(p, 0u);
    const float f0 = floor(t);
    const float c0 = fmod(f0, 78.0f) + 0.00100000005f;
    const float c1 = fmod(f0 + 1.0f, 78.0f) + 0.00100000005f;
    const float2 uv0 = float2((floor(fmod(c0, 6.0f)) + i.uv.x) * 0.166666672f, (floor(c0 * 0.166666672f) + i.uv.y) * 0.0769230798f);
    const float2 uv1 = float2((floor(fmod(c1, 6.0f)) + i.uv.x) * 0.166666672f, (floor(c1 * 0.166666672f) + i.uv.y) * 0.0769230798f);
    const float s0 = bp_tex(p, 0u, uv0).a;
    const float s1 = bp_tex(p, 0u, uv1).a;
    const float a = saturate(bpu_pow22(saturate((s1 - s0) * frac(t) + s0)));
    if (a <= 9.99999975e-05f) discard;   // fcmp ugt: NaN keeps the pixel
    return bpu_out(rgb, a);
}

// Body of bedab6d3ed96 (ps_A56E7230806092F5_e000_bedab6d3ed96.ll:364-462): the map (k 0) at uv distorted by k 1's
// rg (x 0.078 - 0.039) and scrolled 0.01 / s along v; rgb = COLOR.rgb x 1.4 x map x sat(tint)^2.2, alpha =
// sat(COLOR.a x sat(map.a)^2.2 x sat(tint.a)^2.2 x 0.1332), discarded at <= 1e-4. tint = layer0_emissive_tint_color
// (dwords 0-3).
float4 spb_w06u_distorted_tinted(VSOut i, MaterialPass p) {
    const float2 d = bp_tex(p, 1u, i.uv).rg;
    const float2 at = float2((i.uv.x - 0.0390000008f) + d.x * 0.0780000016f,
                             ((i.uv.y - 0.0390000008f) + d.y * 0.0780000016f) + shader_time * 0.00999999978f);
    const float4 m = bp_tex(p, 0u, at);
    const float4 tint = float4(bp_matparam(p, 0u), bp_matparam(p, 4u), bp_matparam(p, 8u), bp_matparam(p, 12u));
    const float3 k = float3(bpu_pow22(saturate(tint.r)), bpu_pow22(saturate(tint.g)), bpu_pow22(saturate(tint.b)));
    const float3 rgb = (i.vtxcol * 1.39999998f) * m.rgb * k;
    const float a = saturate(((i.vtxalpha * bpu_pow22(saturate(m.a))) * bpu_pow22(saturate(tint.a))) * 0.133208513f);
    if (a <= 9.99999975e-05f) discard;   // fcmp ugt: NaN keeps the pixel
    return bpu_out(bp_emissive(rgb), a);
}

// The rails' two-layer emissive (604fb6437641, f0c1398df3b9): layer 1 (c1) over layer 0 (c0) by
// w = sat((BLEND.x - sat(layer1_blend_mask_offset)) * 100), divided by the exposure, then the perframe fog. Both
// layers read the same maps, so their alphas are the same `a`.
float4 spb_w06u_rails(VSOut i, MaterialPass p, float3 c0, float3 c1, float a) {
    const float w = saturate((i.blend.x - saturate(bp_matparam(p, 0u))) * 100.0f);
    const float3 d = camera_pos - i.world;
    const float dist = sqrt(dot(d, d));
    const float3 rgb = (c0 * (1.0f - w) + c1 * w) * bp_inv_exposure();
    return bpu_out(bpu_perframe_fog(rgb, dist, i.world.y), saturate(a));
}

// The rim fields (9d9dd83946f6, c5234fb356ed): a normal-distorted, scrolled mask in two layers under view rims
// r = 1 - v.n faded in from 0.3 m. Layer 1 = 2.23 mask x mask at a quarter scale x sat(tint 1)^2.2 x
// rim(r x rim1_scale, rim1_power) x sat(BLEND.x); layer 2 = 3 mask x sat(tint 2)^2.2 x rim(r, rim2_power), laid
// over by y = 0.1 sat(BLEND.y). Divided by the exposure, then the fog. k 0 = mask, k 1 = normal, k 2 = colour.
float spb_w06u_rim(float r, float power) { return saturate(exp2(log2(abs(r)) * power)); }

float4 spb_w06u_rim_field(VSOut i, MaterialPass p, float rim1_scale, float rim1_power, float rim2_power) {
    const float t = shader_time;
    const float3 d = camera_pos - i.world;
    const float dist = sqrt(dot(d, d));
    const float3 v = d / dist;
    const float3 n = i.normal * rsqrt(dot(i.normal, i.normal));
    const float2 nm = bp_tex(p, 1u, i.uv).rg;
    const float2 uv_a = (i.uv - 0.0384000018f) + nm * 0.0768000036f;
    const float2 uv_b = (i.uv - 0.0378000028f) + nm * 0.0756000057f;
    const float3 m0 = bp_tex(p, 0u, uv_a + float2(0.0f, t * 0.0500000007f)).rgb;
    const float3 m1 = bp_tex(p, 0u, uv_b + float2(0.0f, t * 0.0500000007f)).rgb;
    const float3 m2 = bp_tex(p, 0u, uv_a * 0.25f + t * float2(0.000314146309f, 0.0199975315f)).rgb;
    const float clr = saturate(bpu_pow22(bp_tex(p, 2u, i.uv).a));
    const float3 tint1 = float3(bpu_pow22(bp_matparam(p, 0u)), bpu_pow22(bp_matparam(p, 4u)), bpu_pow22(bp_matparam(p, 8u)));
    const float3 tint2 = float3(bpu_pow22(bp_matparam(p, 16u)), bpu_pow22(bp_matparam(p, 20u)), bpu_pow22(bp_matparam(p, 24u)));
    const float r = 1.0f - dot(v, n);
    const float fade = saturate((dist + -0.300000012f) * 0.370370358f);
    const float x = saturate(i.blend.x);
    const float y = saturate(i.blend.y) * 0.100000024f;
    const float3 l1 = (m0 * 2.23000002f) * m2 * tint1 * (fade * spb_w06u_rim(r * rim1_scale, rim1_power)) * x;
    const float3 l2 = (m1 * 3.0f) * tint2 * (fade * spb_w06u_rim(r, rim2_power));
    const float3 rgb = (l1 * (1.0f - y) + l2 * y) * bp_inv_exposure();
    return bpu_out(bpu_perframe_fog(rgb, dist, i.world.y), (1.0f - y) * ((1.0f - x) * clr + x) + y);
}

#endif
