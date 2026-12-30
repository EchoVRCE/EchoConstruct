// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=45a222761b29 fn=sp_45a222761b29
// @slots 15
// @oracle set=247EE37B4BE581F5 element=0 model=unlit live=1
// 2486a19372bb's mesh-list glow on ps_247EE37B4BE581F5_e000_45a222761b29.ll with no tint (e.rgb as sampled), a discard where
// the alpha is not above 1e-4 (:18-20) and no SV_Target1.
float4 sp_45a222761b29(VSOut i, MaterialPass p) {
    const float4 e = bp_tex(p, 0u, i.uv);
    const float a = saturate(bpu_pow22(e.a));
    if (!(a > 9.99999975e-05f)) {
        discard;
    }
    return bpu_out(bp_emissive(e.rgb), a);
}
