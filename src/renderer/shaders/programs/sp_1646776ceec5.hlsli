// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=1646776ceec5 fn=sp_1646776ceec5
// @slots 12
// @oracle set=E42787809B94473F element=0 model=small3 live=1
// @target1 unit
// G-LIT-LM-EXPO-2T body 3177ce6220 (mesh list): the exposure-divided emissive decal, bpu_exposure.
float4 sp_1646776ceec5(VSOut i, MaterialPass p) { return bpu_exposure(i, p, float3(0.0638857111f, 0.0821989477f, 0.0908225402f), 1.0f); }
