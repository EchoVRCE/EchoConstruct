// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=2ee7d68f9f14 fn=sp_2ee7d68f9f14
// @slots 15
// @oracle set=DE020723DDB98B4D element=0 model=unlit live=1
// @target1 unit
#include "body_w06u.hlsli"
// G-LIT-EXPO-2T body e0c0e14709 (ps_DE020723DDB98B4D_e000_2ee7d68f9f14.ll): k 0 = the emissive map (slot 15).
float4 sp_2ee7d68f9f14(VSOut i, MaterialPass p) { return spb_w06u_emissive_expo(i, p, float3(0.150000006f, 0.109487921f, 0.0918098465f)); }
