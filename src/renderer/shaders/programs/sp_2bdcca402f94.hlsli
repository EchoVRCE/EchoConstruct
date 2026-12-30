// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=2bdcca402f94 fn=sp_2bdcca402f94
// @slots 15
// @param 0 0 layer0_emissive_map_voffset
// @param 1 0 layer0_emissive_intensity
// @oracle set=767C900F080E6517 element=0 model=unlit live=1
// @target1 unit
#include "body_w06u.hlsli"
// 1e576e185c3d's arrow (same slots) with the mask tinted per channel by (0.0090214815, 0.602220476, 1) and the rim
// colour (0.333956718, 0.61438328, 0.638000011) (:52-92).
float4 sp_2bdcca402f94(VSOut i, MaterialPass p) { return spb_w06u_arrow_rim_k3(i, p, float3(0.0090214815f, 0.602220476f, 1.0f), 0.880999982f, 2.079f,
                                                                       float3(0.333956718f, 0.61438328f, 0.638000011f)); }
