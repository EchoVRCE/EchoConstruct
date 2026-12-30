// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=e859c2688701 fn=sp_e859c2688701
// @slots 15
// @oracle set=C07A064008FC7CA5 element=0 model=unlit live=1
// @target1 unit
#include "body_w06u.hlsli"
// G-LIT-EXPO-2T body e0c0e14709 (ps_C07A064008FC7CA5_e000_e859c2688701.ll): k 0 = the emissive map (slot 15).
float4 sp_e859c2688701(VSOut i, MaterialPass p) { return spb_w06u_emissive_expo(i, p, float3(0.0500000007f, 0.0364959724f, 0.0306032803f)); }
