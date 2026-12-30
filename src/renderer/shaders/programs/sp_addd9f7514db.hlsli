// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=addd9f7514db fn=sp_addd9f7514db
// @slots 35,33,26,34,40,31,29,32,39,41,37,38
// @oracle set=53CC11CDBDF95175 element=0 model=static live=1
// 0615d38f8d00's surface in its glow permutation (ps_53CC11CDBDF95175_e000_addd9f7514db.ll), spb_blend2_glow_surface with the glow
// tint (8.0f, 1.1121788f, 0.0950501487f), lit by 89ef's bpl_composite_lit + sps_dir_light. Slots traced per sample site.
#include "body_lm_static_layers.hlsli"
float4 sp_addd9f7514db(VSOut i, MaterialPass p) {
    const BplFrame f = bpl_frame(i);
    float3 glow;
    const BplSurface s = spb_blend2_glow_surface(i, p, f, float3(8.0f, 1.1121788f, 0.0950501487f), glow);
    return bpl_composite_lit(i, f, s, glow, sps_dir_light(i, s, camera_pos, bpl_dir_occ(i)));
}
