// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=a7795786d977 fn=sp_a7795786d977
// @slots 31,30,29,32,34,36,37
// @oracle set=B464BFE33DBEF3C5 element=0 model=volume_static live=1
// G-LIT-DECAL-LM-VOL-2T, body 5e1ea706d7 on static instances (ps_B464BFE33DBEF3C5_e000_a7795786d977.ll):
// spb_layer_glow_surface with an orange glow (:795-958; its blue is pow(0, 2.2), 0 at run time) lit by
// 2c0d9001f8's sps_vol_static_lit, the glow added after the probe. Slots traced per sample site.
#include "body_layer_surfaces.hlsli"
float4 sp_a7795786d977(VSOut i, MaterialPass p) {
    const BplFrame f = bpl_frame(i);
    float3 glow;
    const BplSurface s = spb_layer_glow_surface(i, p, f, float3(1.0f, 0.186988786f, 0.0f), glow);
    return sps_vol_static_lit_emissive(i, f, s, glow);
}
