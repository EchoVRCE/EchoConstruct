// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=39b28ca5b5ac fn=sp_39b28ca5b5ac
// @slots 25,20,21,24,34,28,27,29,33,35,31,32
// @oracle set=D8DD774ABDFFDF47 element=0 model=dynlit3 live=1
// 6cfae382a0c3's surface in its glow permutation (ps_D8DD774ABDFFDF47_e000_39b28ca5b5ac.ll), spb_blend2_glow_surface with the glow
// tint (0.0890090019f, 3.02940702f, 5.78137779f), lit by spd3_volume_lit. Slots traced per sample site.
#include "body_layer_surfaces.hlsli"
float4 sp_39b28ca5b5ac(VSOut i, MaterialPass p) {
    const BplFrame f = bpl_frame(i);
    float3 glow;
    const BplSurface s = spb_blend2_glow_surface(i, p, f, float3(0.0890090019f, 3.02940702f, 5.78137779f), glow);
    return spd3_volume_lit(i, f, s, glow);
}
