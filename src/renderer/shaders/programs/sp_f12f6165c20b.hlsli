// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=f12f6165c20b fn=sp_f12f6165c20b
// @slots 15
// @oracle set=FA684E64CED65483 element=0 model=small3 live=1
// @target1 unit
// combustion mesh-list emissive decal (ps_FA684E64CED65483_e000_f12f6165c20b.ll): bpu_exposure, blue weighted by pow(0, 2.2).
float4 sp_f12f6165c20b(VSOut i, MaterialPass p) { return bpu_exposure(i, p, float3(0.5f, 0.0934943929f, 0.5f), bpu_pow22_zero()); }
