// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=792f90214c71 fn=sp_792f90214c71
// @slots 15
// @param 0 0 layer0_emissive_intensity
// @param 4 0 layer0_emissive_tint_color
// @param 5 1 layer0_emissive_tint_color
// @param 6 2 layer0_emissive_tint_color
// @param 7 3 layer0_emissive_tint_color
// @oracle set=635F8E530EE585D3 element=0 model=unlit live=1
// cff065438dc4's distance-faded emissive with a vertex colour and a tint (ps_635F8E530EE585D3_e000_792f90214c71.ll:
// 199-313): rgb = emi.rgb x COLOR.rgb x intensity x sat(tint.rgb)^2.2 x sat((d - 2) / 6) (1 - sat((d - 35) / 5)),
// alpha = sat(COLOR.a x sat(emi.a)^2.2 x sat(tint.a)^2.2). emi at (u, 2v).
float4 sp_792f90214c71(VSOut i, MaterialPass p) {
    const float3 d = camera_pos - i.world;
    const float dist = sqrt(dot(d, d));
    const float4 e = bp_tex(p, 0u, float2(i.uv.x, i.uv.y * 2.0f));
    const float intensity = bp_matparam(p, 0u);
    const float4 tint = float4(bp_matparam(p, 16u), bp_matparam(p, 20u), bp_matparam(p, 24u), bp_matparam(p, 28u));
    const float3 k = float3(bpu_pow22(tint.r), bpu_pow22(tint.g), bpu_pow22(tint.b));
    const float fade = (1.0f - saturate((dist + -35.0f) * 0.200000003f)) * saturate((dist + -2.0f) * 0.166666672f);
    const float3 rgb = e.rgb * i.vtxcol * intensity * k * fade;
    const float a = saturate((i.vtxalpha * bpu_pow22(e.a)) * bpu_pow22(tint.a));
    if (a <= 9.99999975e-05f) discard;   // fcmp ugt: NaN keeps the pixel
    return bpu_out(bp_emissive(rgb), a);
}
