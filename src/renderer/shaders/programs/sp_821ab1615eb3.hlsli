// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=821ab1615eb3 fn=sp_821ab1615eb3
// @slots 12
// @oracle set=7A2A2E52D176023D element=0 model=small3 live=1
// @target1 unit
// G-LIT-LM-EXPO-2T body 3177ce6220 (mesh list; dyson's bp_046974A315AF7E47): the exposure-divided emissive decal, bpu_exposure.
float4 sp_821ab1615eb3(VSOut i, MaterialPass p) { return bpu_exposure(i, p, float3(0.5f, 0.129513428f, 0.113568299f), 1.0f); }
