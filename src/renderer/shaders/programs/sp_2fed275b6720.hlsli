// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=2fed275b6720 fn=sp_2fed275b6720
// @slots 16
// @oracle set=D3AB68648F6ACC8B element=0 model=small3 live=1
// @target1 unit
#include "body_w06l.hlsli"
// 5965d2c38ccf's glow on ps_D3AB68648F6ACC8B_e000_2fed275b6720.ll with COLOR.rgb x 1.25. k 0 = the glow map.
float4 sp_2fed275b6720(VSOut i, MaterialPass p) {
    const float4 t = bp_tex(p, 0u, i.uv);
    const float d = length(camera_pos - i.world);
    const float3 rgb = i.vtxcol * 1.25f * t.rgb * bp_inv_exposure();
    return bpu_out(bpl_perframe_fog(bp_emissive(rgb), d, i.world.y), saturate(i.vtxalpha * bpu_pow22(t.a)));
}
