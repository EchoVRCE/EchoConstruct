// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=117ddefe4a9a fn=sp_117ddefe4a9a
// @slots 12
// @oracle set=87CF2C11252568EF element=0 model=small3 live=1
// @target1 unit
// G-LIT-LM-EXPO-2T body 3177ce6220 (mesh list; dyson's bp_2BFC98C6DC931705): the exposure-divided emissive decal, bpu_exposure.
float4 sp_117ddefe4a9a(VSOut i, MaterialPass p) { return bpu_exposure(i, p, float3(0.031907551f, 0.347040415f, 0.5f), 1.0f); }
