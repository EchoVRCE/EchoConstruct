// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=6818150d5b6a fn=sp_6818150d5b6a
// @slots 15
// @oracle set=D96D2CA2AAED5BA5 element=0 model=unlit live=1
// body fd37b3f6ad (ps_D96D2CA2AAED5BA5_e000_6818150d5b6a.ll:398-492): emi at (0.4 u + 0.362523139f t, v + 0.169047296f t), t = k_time0_x;
// rim = clamp(|dot(v, n)|^2.71000004f, 0, 1); rgb = emi.rgb * k + rim * 4.35275269f; alpha = sat(emi.a^2.2) * rim. k 0 = emi.
float4 sp_6818150d5b6a(VSOut i, MaterialPass p) {
    const float3 d = camera_pos - i.world;
    const float3 v = d / sqrt(dot(d, d));
    const float3 n = rsqrt(dot(i.normal, i.normal)) * i.normal;
    const float4 e = bp_tex(p, 0u, float2(shader_time * 0.362523139f + i.uv.x * 0.400000006f, shader_time * 0.169047296f + i.uv.y));
    const float rim = min(max(exp2(log2(abs(dot(v, n))) * 2.71000004f), 0.0f), 1.0f);
    const float a = saturate(bpu_pow22(e.a)) * rim;
    if (a <= 9.99999975e-05f) discard;
    return bpu_out(bp_emissive(e.rgb * float3(150.0f, 134.907623f, 64.7010498f)) + rim * 4.35275269f, a);
}
