// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=8b466b82a73a fn=sp_8b466b82a73a
// @slots 16
// @oracle set=2DDAE27989291F71 element=0 model=small3 live=1
// @target1 unit
#include "body_w06l.hlsli"
// 5965d2c38ccf's glow on ps_2DDAE27989291F71_e000_8b466b82a73a.ll with the rgb faded in over 3-10 m;
// alpha unfaded. k 0 = the glow map.
float4 sp_8b466b82a73a(VSOut i, MaterialPass p) {
    const float4 t = bp_tex(p, 0u, i.uv);
    const float d = length(camera_pos - i.world);
    const float3 rgb = t.rgb * i.vtxcol * bp_inv_exposure() * saturate((d - 3.0f) * 0.142857149f);
    return bpu_out(bpl_perframe_fog(bp_emissive(rgb), d, i.world.y), saturate(i.vtxalpha * bpu_pow22(t.a)));
}
