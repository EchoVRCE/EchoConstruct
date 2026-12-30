// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=96a692e6c14d fn=sp_96a692e6c14d
// @slots 21
// @oracle set=72E79BC5BFCAEFBB element=0 model=small3 live=1
// @target1 unit
// G-LIT-LM-EXPO-2T body 3177ce6220 (static mesh: its own SGShaderInputs layout): the exposure-divided emissive decal, bpu_exposure.
float4 sp_96a692e6c14d(VSOut i, MaterialPass p) { return bpu_exposure(i, p, float3(0.0500000007f, 0.0364959724f, 0.0306032803f), 1.0f); }
