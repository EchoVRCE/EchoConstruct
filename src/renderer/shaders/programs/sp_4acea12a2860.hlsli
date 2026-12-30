// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=4acea12a2860 fn=sp_4acea12a2860
// @slots 15
// @oracle set=BEA668A20365515D element=0 model=unlit live=1
// @target1 unit
// combustion mesh-list glow (ps_BEA668A20365515D_e000_4acea12a2860.ll): emi.rgb * k, alpha = sat(emi.a^2.2); no exposure.
float4 sp_4acea12a2860(VSOut i, MaterialPass p) {
    const float4 e = bp_tex(p, 0u, i.uv);
    return bpu_out(bp_emissive(e.rgb * float3(0.0500000007f, 0.0364959724f, 0.0306032803f)), saturate(bpu_pow22(e.a)));
}
