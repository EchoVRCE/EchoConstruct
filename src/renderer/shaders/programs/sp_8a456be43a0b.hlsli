// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=8a456be43a0b fn=sp_8a456be43a0b
// @slots 15
// @oracle set=D6E2959550D181C7 element=0 model=unlit live=1
// @target1 unit
#include "body_w06u.hlsli"
// G-LIT-EXPO-2T body e0c0e14709 (ps_D6E2959550D181C7_e000_8a456be43a0b.ll): k 0 = the emissive map (slot 15).
float4 sp_8a456be43a0b(VSOut i, MaterialPass p) { return spb_w06u_emissive_expo(i, p, float3(0.031907551f, 0.347040415f, 0.5f)); }
