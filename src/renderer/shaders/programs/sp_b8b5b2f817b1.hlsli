// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=b8b5b2f817b1 fn=sp_b8b5b2f817b1
// @slots 29,27,20,28,34,25,23,26,33,35,31,32
// @oracle set=62E3E88C5E04DF7F element=0 model=dynlit3 live=1
// 6cfae382a0c3's surface in its glow permutation (ps_62E3E88C5E04DF7F_e000_b8b5b2f817b1.ll), spb_blend2_glow_surface with the glow
// tint (8.0f, 1.1121788f, 0.0950501487f), lit by spd3_volume_lit. Slots traced per sample site.
#include "body_layer_surfaces.hlsli"
float4 sp_b8b5b2f817b1(VSOut i, MaterialPass p) {
    const BplFrame f = bpl_frame(i);
    float3 glow;
    const BplSurface s = spb_blend2_glow_surface(i, p, f, float3(8.0f, 1.1121788f, 0.0950501487f), glow);
    return spd3_volume_lit(i, f, s, glow);
}
