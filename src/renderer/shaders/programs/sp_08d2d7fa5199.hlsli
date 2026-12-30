// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=08d2d7fa5199 fn=sp_08d2d7fa5199
// @slots 16
// @oracle set=13ED422C1B684B6F element=0 model=small3 live=1
// G-LIT-1T body 44d148960d (ps_13ED422C1B684B6F_e000_08d2d7fa5199.ll), the gauss minimap decal: spb_w06l_emissive_fog. k 0 = SGShaderInputs
// dword 16, the decal colour map. SV_Target1 is not written by this PS.
#include "body_w06l.hlsli"
float4 sp_08d2d7fa5199(VSOut i, MaterialPass p) { return spb_w06l_emissive_fog(i, p); }
