// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=5965d2c38ccf fn=sp_5965d2c38ccf
// @slots 16
// @oracle set=06B35366418F5F93 element=0 model=small3 live=1
// @target1 unit
#include "body_w06l.hlsli"
// G-LIT-1T glow (ps_06B35366418F5F93_e000_5965d2c38ccf.ll): map.rgb x COLOR.rgb, exposure-divided, through the
// perframe fog at the eye distance; a = sat(COLOR.a x map.a^2.2). k 0 = the glow map.
float4 sp_5965d2c38ccf(VSOut i, MaterialPass p) {
    const float4 t = bp_tex(p, 0u, i.uv);
    const float d = length(camera_pos - i.world);
    const float3 rgb = t.rgb * i.vtxcol * bp_inv_exposure();
    return bpu_out(bpl_perframe_fog(bp_emissive(rgb), d, i.world.y), saturate(i.vtxalpha * bpu_pow22(t.a)));
}
