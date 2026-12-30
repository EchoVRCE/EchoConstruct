// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=07b22718bf35 fn=sp_07b22718bf35
// @slots 12
// @oracle set=16F8B32AAD3CA0EF element=0 model=small3 live=1
// @target1 unit
// G-LIT-LM-EXPO-2T body 3177ce6220 (mesh list): the exposure-divided emissive decal, bpu_exposure.
float4 sp_07b22718bf35(VSOut i, MaterialPass p) { return bpu_exposure(i, p, float3(0.150000006f, 0.109487921f, 0.0918098465f), 1.0f); }
