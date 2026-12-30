// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=37bbe4037d35 fn=sp_37bbe4037d35
// @slots 15
// @oracle set=CFAB32B3B19742CD element=0 model=unlit live=1
// @target1 unit
#include "body_w06u.hlsli"
// G-LIT-EXPO-2T body e0c0e14709 (ps_CFAB32B3B19742CD_e000_37bbe4037d35.ll): k 0 = the emissive map (slot 15).
float4 sp_37bbe4037d35(VSOut i, MaterialPass p) { return spb_w06u_emissive_expo(i, p, float3(0.0638857111f, 0.0821989477f, 0.0908225402f)); }
