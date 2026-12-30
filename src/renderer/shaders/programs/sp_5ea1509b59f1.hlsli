// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=5ea1509b59f1 fn=sp_5ea1509b59f1
// @slots 15
// @oracle set=03251293548D9A63 element=0 model=unlit live=1
// @target1 unit
#include "body_w06u.hlsli"
// G-LIT-EXPO-2T body e0c0e14709 (ps_03251293548D9A63_e000_5ea1509b59f1.ll): k 0 = the emissive map (slot 15).
float4 sp_5ea1509b59f1(VSOut i, MaterialPass p) { return spb_w06u_emissive_expo(i, p, float3(0.127457961f, 0.0958369747f, 0.112620689f)); }
