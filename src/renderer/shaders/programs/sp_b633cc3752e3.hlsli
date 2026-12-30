// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=b633cc3752e3 fn=sp_b633cc3752e3
// @slots 15
// @oracle set=65DA27AC013900D7 element=0 model=small3 live=1
// @target1 unit
// combustion mesh-list emissive decal (ps_65DA27AC013900D7_e000_b633cc3752e3.ll): bpu_exposure, blue weighted by pow(0, 2.2).
float4 sp_b633cc3752e3(VSOut i, MaterialPass p) { return bpu_exposure(i, p, float3(1.0f, 0.186988786f, 1.0f), bpu_pow22_zero()); }
