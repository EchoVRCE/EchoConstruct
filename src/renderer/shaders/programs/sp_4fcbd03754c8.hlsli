// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=4fcbd03754c8 fn=sp_4fcbd03754c8
// @slots 12
// @oracle set=8F03CE0630A44F41 element=0 model=small3 live=1
// @target1 unit
// G-LIT-LM-EXPO-2T body 3177ce6220 (mesh list; dyson's bp_8F03CE0630A44F41): the exposure-divided emissive decal, bpu_exposure.
float4 sp_4fcbd03754c8(VSOut i, MaterialPass p) { return bpu_exposure(i, p, float3(0.127457961f, 0.0958369747f, 0.112620689f), 1.0f); }
