// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=604fb6437641 fn=sp_604fb6437641
// @slots 17
// @param 0 0 layer1_blend_mask_offset
// @oracle set=140D1BEC723EC4E7 element=0 model=unlit live=1
// The rails shell (ps_140D1BEC723EC4E7_e000_604fb6437641.ll:430-612): spb_w06u_rails with both layers emi.rgb x k at
// (u, 4v), alpha sat(emi.a)^2.2.
#include "body_w06u.hlsli"
float4 sp_604fb6437641(VSOut i, MaterialPass p) {
    const float4 e = bp_tex(p, 0u, float2(i.uv.x, i.uv.y * 4.0f));
    return spb_w06u_rails(i, p, e.rgb * float3(4.51136637f, 0.834134102f, 1.92228603f),
                          e.rgb * float3(0.317049444f, 2.58804202f, 4.33603334f), bpu_pow22(e.a));
}
