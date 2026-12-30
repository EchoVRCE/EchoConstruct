// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=2486a19372bb fn=sp_2486a19372bb
// @slots 15
// @oracle set=4437831BD27288A5 element=0 model=unlit live=1
// @target1 unit
// 4acea12a2860's program on ps_4437831BD27288A5_e000_2486a19372bb.ll (same slots): 0.0364959724 -> 0.027399648, 0.0500000007 -> 0.0212952364, 0.0306032803 -> 0.0302741807.
float4 sp_2486a19372bb(VSOut i, MaterialPass p) {
    const float4 e = bp_tex(p, 0u, i.uv);
    return bpu_out(bp_emissive(e.rgb * float3(0.0212952364f, 0.027399648f, 0.0302741807f)), saturate(bpu_pow22(e.a)));
}
