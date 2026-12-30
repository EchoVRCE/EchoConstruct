// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=6cfae382a0c3 fn=sp_6cfae382a0c3
// @slots 28,22,21,29,31,26,20,27,25,32
// @oracle set=1C72286494E5ECA3 element=0 model=dynlit3 live=1
// 0e9656122a4b's program on ps_1C72286494E5ECA3_e000_6cfae382a0c3.ll (slots traced per sample site): 0.310000002 -> 0.0, 1.53846157 -> 1.35317993.
#include "body_layer_surfaces.hlsli"
float4 sp_6cfae382a0c3(VSOut i, MaterialPass p) {
    const BplFrame f = bpl_frame(i);
    return spd3_volume_lit(i, f, spb_blend2_surface(i, p, f, float2(1.0f, 0.25f), 0.0f, 1.35317993f), float3(0.0f, 0.0f, 0.0f));
}
