// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=255e1afbed0a fn=sp_255e1afbed0a
// @slots 16
// @oracle set=FF55DD955AE431B3 element=0 model=small3 live=1
// G-LIT-1T body 44d148960d (ps_FF55DD955AE431B3_e000_255e1afbed0a.ll), the dyson minimap decal: spb_w06l_emissive_fog. k 0 = SGShaderInputs
// dword 16, the decal colour map. SV_Target1 is not written by this PS.
#include "body_w06l.hlsli"
float4 sp_255e1afbed0a(VSOut i, MaterialPass p) { return spb_w06l_emissive_fog(i, p); }
