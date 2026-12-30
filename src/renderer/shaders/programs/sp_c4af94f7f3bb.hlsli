// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=c4af94f7f3bb fn=sp_c4af94f7f3bb
// @slots 15
// @oracle set=834387F88197BB1F element=0 model=small3 live=1
// @target1 unit
// combustion mesh-list emissive decal (ps_834387F88197BB1F_e000_c4af94f7f3bb.ll): dyson's bp_358499A509D6E0ED code, bpu_exposure.
float4 sp_c4af94f7f3bb(VSOut i, MaterialPass p) { return bpu_exposure(i, p, float3(0.063815102f, 0.69408083f, 1.0f), 1.0f); }
