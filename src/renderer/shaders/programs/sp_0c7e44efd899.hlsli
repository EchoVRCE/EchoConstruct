// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=0c7e44efd899 fn=sp_0c7e44efd899
// @slots 31,33,32,30,40,34,29,36,35,41
// @oracle set=B12EC7DED0DE695D element=0 model=volume_static live=1
// G-LIT-DECAL-LM-VOL-2T, body fa65873b56 on static instances (ps_B12EC7DED0DE695D_e000_0c7e44efd899.ll):
// abc8d2e10e's two composite layers (spb_blend2_surface: mask at (u, v / 4) raised by 0.31, gain 1 / 0.65;
// :812-1055) lit by 2c0d9001f8's sps_vol_static_lit, which the rest of the body matches. Slots traced per
// sample site.
#include "body_layer_surfaces.hlsli"
float4 sp_0c7e44efd899(VSOut i, MaterialPass p) {
    const BplFrame f = bpl_frame(i);
    return sps_vol_static_lit(i, f, spb_blend2_surface(i, p, f, float2(1.0f, 0.25f), 0.310000002f, 1.53846157f));
}
