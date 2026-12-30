// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=e0a69f66dc22 fn=sp_e0a69f66dc22
// @slots 24,28,20,23,34,21,29,22,33,35,31,32
// @oracle set=B09B45375568FCBB element=0 model=dynlit3 live=1
// 0496cb1e11e2's surface in its glow permutation (ps_B09B45375568FCBB_e000_e0a69f66dc22.ll), spb_blend2_glow_surface with the glow
// tint (8.0f, 2.10539722f, 3.71792531f), lit by spd3_volume_lit. Slots traced per sample site.
#include "body_layer_surfaces.hlsli"
float4 sp_e0a69f66dc22(VSOut i, MaterialPass p) {
    const BplFrame f = bpl_frame(i);
    float3 glow;
    const BplSurface s = spb_blend2_glow_surface(i, p, f, float3(8.0f, 2.10539722f, 3.71792531f), glow);
    return spd3_volume_lit(i, f, s, glow);
}
