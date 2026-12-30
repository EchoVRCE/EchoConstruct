// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=6d87353874b6 fn=sp_6d87353874b6
// @slots 34,29,30,33,43,37,36,38,42,44,40,41
// @oracle set=8095870ED4DA2159 element=0 model=volume_static live=1
// 57622c211db8's surface in its glow permutation (ps_8095870ED4DA2159_e000_6d87353874b6.ll), spb_blend2_glow_surface with the glow
// tint (0.0890090019f, 3.02940702f, 5.78137779f), lit by 2c0d9001f8's sps_vol_static_lit_emissive. Slots traced per sample site.
#include "body_layer_surfaces.hlsli"
float4 sp_6d87353874b6(VSOut i, MaterialPass p) {
    const BplFrame f = bpl_frame(i);
    float3 glow;
    const BplSurface s = spb_blend2_glow_surface(i, p, f, float3(0.0890090019f, 3.02940702f, 5.78137779f), glow);
    return sps_vol_static_lit_emissive(i, f, s, glow);
}
