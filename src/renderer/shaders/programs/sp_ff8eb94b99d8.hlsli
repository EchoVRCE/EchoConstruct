// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=ff8eb94b99d8 fn=sp_ff8eb94b99d8
// @slots 19,18
// @param 0 0 layer1_emissive_map_voffset
// @param 1 0 layer1_emissive_intensity
// @oracle set=948ABCAD0CB7FC91 element=0 model=dynlit3 live=1
// G-LIT-LM-VOL-REFL-MP-1T (body a8163d9caa, the representative), the combat levels' catapult strip arrows:
// spd3_scroll_mask. COLOR is the dynamic VS's pow(COLOR0, 2.2) (no instance colour), BLEND.x and COLOR.a raw.
float4 sp_ff8eb94b99d8(VSOut i, MaterialPass p) { return spd3_scroll_mask(i, p, float3(0.0090214815f, 0.579546332f, 1.0f)); }
