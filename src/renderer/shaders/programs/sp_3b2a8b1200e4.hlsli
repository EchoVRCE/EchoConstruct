// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=3b2a8b1200e4 fn=sp_3b2a8b1200e4
// @slots 15
// @oracle set=ECFAB0BEA0D2B9CB element=0 model=unlit live=1
// @target1 unit
#include "body_w06u.hlsli"
// G-LIT-EXPO-2T body e0c0e14709 (ps_ECFAB0BEA0D2B9CB_e000_3b2a8b1200e4.ll): k 0 = the emissive map (slot 15).
float4 sp_3b2a8b1200e4(VSOut i, MaterialPass p) { return spb_w06u_emissive_expo(i, p, float3(0.0425904728f, 0.054799296f, 0.0605483614f)); }
