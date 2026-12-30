// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=937279efd8df fn=sp_937279efd8df
// @slots 15,16,17
// @param 0 0 layer1_emissive_tint_color
// @param 1 1 layer1_emissive_tint_color
// @param 2 2 layer1_emissive_tint_color
// @param 3 3 layer1_emissive_tint_color
// @param 4 0 layer0_emissive_tint_color
// @param 5 1 layer0_emissive_tint_color
// @param 6 2 layer0_emissive_tint_color
// @param 7 3 layer0_emissive_tint_color
// @oracle set=0F220DA3719E4BA3 element=0 model=unlit live=1
// Laser filler smoke (ps_0F220DA3719E4BA3_e000_937279efd8df.ll:368-567): q = uv - 0.12 + 0.24 flow.rg (flow at uv / 2,
// scrolled); layer 0 = 8 noise(q).rgb x sat(tint 0)^2.2, layer 1 = 40 noise(uv).rgb x sat(tint 1)^2.2 x sat(BLEND.x),
// each noise sample scrolled; rgb = (layer 1 + layer 0) x COLOR.rgb. Alpha n = sat(COLOR.a^2 x smoke.a^2.2 x
// noise.a^2.2 x tint n.a^2.2 x 0.0474), smoke at 5q / 5uv scrolled; alpha = sat(BLEND.x) alpha 1 + alpha 0.
// k 0 = flow, k 1 = smoke, k 2 = noise.
float4 sp_937279efd8df(VSOut i, MaterialPass p) {
    const float t = shader_time;
    const float2 f = bp_tex(p, 0u, i.uv * 0.5f + t * float2(0.0207911711f, 0.0978147611f)).rg;
    const float2 q = (i.uv - 0.119999997f) + f * 0.239999995f;
    const float s0 = bp_tex(p, 1u, q * 5.0f + t * float2(-0.0129409526f, 0.0482962914f)).a;
    const float s1 = bp_tex(p, 1u, i.uv * 5.0f + t * float2(-0.0517638102f, 0.193185166f)).a;
    const float4 n0 = bp_tex(p, 2u, q + t * float2(-0.0087155737f, 0.0996194705f));
    const float4 n1 = bp_tex(p, 2u, i.uv + t * float2(-0.0348622948f, 0.398477882f));
    const float4 tint1 = float4(bp_matparam(p, 0u), bp_matparam(p, 4u), bp_matparam(p, 8u), bp_matparam(p, 12u));
    const float4 tint0 = float4(bp_matparam(p, 16u), bp_matparam(p, 20u), bp_matparam(p, 24u), bp_matparam(p, 28u));
    const float aa = i.vtxalpha * i.vtxalpha;
    const float a0 = saturate((((aa * bpu_pow22(s0)) * bpu_pow22(n0.a)) * bpu_pow22(tint0.a)) * 0.0473661385f);
    const float a1 = saturate((((aa * bpu_pow22(s1)) * bpu_pow22(n1.a)) * bpu_pow22(tint1.a)) * 0.0473661385f);
    const float b = saturate(i.blend.x);
    const float a = b * a1 + a0;
    if (a <= 9.99999975e-05f) discard;   // fcmp ugt: NaN keeps the pixel
    const float3 c0 = (n0.rgb * 8.0f) * float3(bpu_pow22(tint0.r), bpu_pow22(tint0.g), bpu_pow22(tint0.b));
    const float3 c1 = (n1.rgb * 40.0f) * float3(bpu_pow22(tint1.r), bpu_pow22(tint1.g), bpu_pow22(tint1.b)) * b;
    return bpu_out((c1 + c0) * i.vtxcol, a);
}
