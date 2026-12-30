// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=325c90b85b95 fn=sp_325c90b85b95
// @slots 15
// @param 0 0 layer0_emissive_map_voffset
// @param 1 0 layer0_emissive_intensity
// @oracle set=2BBFDF72891C8A73 element=0 model=unlit live=1
// @target1 unit
#include "body_w06u.hlsli"
// G-UNLIT-MP-2T body becaac6fcd (ps_2BBFDF72891C8A73_e000_325c90b85b95.ll): k 0 = the arrow mask (slot 15).
float4 sp_325c90b85b95(VSOut i, MaterialPass p) { return spb_w06u_arrow_rim(i, p, float2(0.246800616f, 0.0342301093f), 0.880999982f, 2.079f, float3(0.638000011f, 0.438325375f, 0.292893142f)); }
