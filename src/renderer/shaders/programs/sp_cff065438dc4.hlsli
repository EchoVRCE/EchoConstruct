// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=cff065438dc4 fn=sp_cff065438dc4
// @slots 21
// @oracle set=4DA24BBEC43B8AE3 element=0 model=unlit live=1
// body eb006fc1e9 (ps_4DA24BBEC43B8AE3_e000_cff065438dc4.ll:412-509): emi at (u, 2v); rgb = (emi.rgb * k) / exp2(exposure), blue
// then * pow(0, 2.2), all * sat(dist / 5) * (1 - sat((dist - 4) / 10)); alpha = sat(emi.a^2.2). k 0 = emi.
float4 sp_cff065438dc4(VSOut i, MaterialPass p) {
    const float3 d = camera_pos - i.world;
    const float dist = sqrt(dot(d, d));
    const float4 e = bp_tex(p, 0u, float2(i.uv.x, i.uv.y * 2.0f));
    const float inv = bp_inv_exposure();
    const float fade = (1.0f - saturate((dist + -4.0f) * 0.100000001f)) * saturate(dist * 0.200000003f);
    const float3 rgb = float3((e.r * 3.0f) * inv, (e.g * 0.560966372f) * inv, ((e.b * 3.0f) * inv) * bpu_pow22_zero()) * fade;
    const float a = saturate(bpu_pow22(e.a));
    if (a <= 9.99999975e-05f) discard;
    return bpu_out(bp_emissive(rgb), a);
}
