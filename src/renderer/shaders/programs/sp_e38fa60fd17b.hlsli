// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=e38fa60fd17b fn=sp_e38fa60fd17b
// @slots 30,33,32,29,34,36,37
// @oracle set=4464C41C9074D3DB element=0 model=volume_static live=1
// 7a3f19ac59e9's program on ps_4464C41C9074D3DB_e000_e38fa60fd17b.ll (slots traced per sample site): 1 -> 0.5, 0.186988786 -> 0.0934943929.
#include "body_layer_surfaces.hlsli"
float4 sp_e38fa60fd17b(VSOut i, MaterialPass p) {
    const BplFrame f = bpl_frame(i);
    float3 glow;
    const BplSurface s = spb_layer_glow_surface(i, p, f, float3(0.5f, 0.0934943929f, 0.0f), glow);
    return sps_vol_static_lit_emissive(i, f, s, glow);
}
