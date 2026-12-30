// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=042a821801b8 fn=sp_042a821801b8
// @slots 19,18
// @param 0 0 layer1_emissive_map_voffset
// @param 1 0 layer1_emissive_intensity
// @oracle set=10432E995FD2273D element=0 model=dynlit3 live=1
// Body a8163d9caa: sp_ff8eb94b99d8 with its own layer-1 emissive colour (.ll:738-739), slots and params alike.
float4 sp_042a821801b8(VSOut i, MaterialPass p) { return spd3_scroll_mask(i, p, float3(1.0f, 0.133208513f, 0.227136597f)); }
