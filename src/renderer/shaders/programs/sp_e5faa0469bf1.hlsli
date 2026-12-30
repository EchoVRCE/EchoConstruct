// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=e5faa0469bf1 fn=sp_e5faa0469bf1
// @slots 33,30,31,32,35,36,40,39,34
// @oracle set=E0214F27DD4BB09D element=0 model=volume_static live=1
// G-LIT-DECAL-LM-VOL-2T, body a9aaf05ac2 on static instances (ps_E0214F27DD4BB09D_e000_e5faa0469bf1.ll): the
// composite surface under the BLEND.x colour-swatch paint (spl3_paint_surface; :808-1008) lit by 2c0d9001f8's
// sps_vol_static_lit, which the rest of the body matches. Slots traced per sample site.
#include "body_layer_surfaces.hlsli"
float4 sp_e5faa0469bf1(VSOut i, MaterialPass p) {
    const BplFrame f = bpl_frame(i);
    return sps_vol_static_lit(i, f, spl3_paint_surface(i, p, f));
}
