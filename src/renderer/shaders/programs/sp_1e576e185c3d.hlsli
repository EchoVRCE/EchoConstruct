// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=1e576e185c3d fn=sp_1e576e185c3d
// @slots 15
// @param 0 0 layer0_emissive_map_voffset
// @param 1 0 layer0_emissive_intensity
// @oracle set=17DB499AE07D9DAD element=0 model=unlit live=1
// @target1 unit
#include "body_w06u.hlsli"
// G-UNLIT-MP-2T body becaac6fcd (ps_17DB499AE07D9DAD_e000_1e576e185c3d.ll): k 0 = the arrow mask (slot 15).
float4 sp_1e576e185c3d(VSOut i, MaterialPass p) { return spb_w06u_arrow_rim(i, p, float2(0.133208513f, 0.227136597f), 0.624000013f, 4.75199986f, float3(0.638000011f, 0.289305031f, 0.442823589f)); }
