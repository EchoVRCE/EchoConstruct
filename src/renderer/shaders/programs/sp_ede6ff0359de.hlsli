// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=ede6ff0359de fn=sp_ede6ff0359de
// @slots 31,26,27,30,40,34,33,35,39,41,37,38
// @oracle set=6A5D0693AB8694D9 element=0 model=static live=1
// 0615d38f8d00's surface in its glow permutation (ps_6A5D0693AB8694D9_e000_ede6ff0359de.ll), spb_blend2_glow_surface with the glow
// tint (0.0890090019f, 3.02940702f, 5.78137779f), lit by 89ef's bpl_composite_lit + sps_dir_light. Slots traced per sample site.
#include "body_lm_static_layers.hlsli"
float4 sp_ede6ff0359de(VSOut i, MaterialPass p) {
    const BplFrame f = bpl_frame(i);
    float3 glow;
    const BplSurface s = spb_blend2_glow_surface(i, p, f, float3(0.0890090019f, 3.02940702f, 5.78137779f), glow);
    return bpl_composite_lit(i, f, s, glow, sps_dir_light(i, s, camera_pos, bpl_dir_occ(i)));
}
