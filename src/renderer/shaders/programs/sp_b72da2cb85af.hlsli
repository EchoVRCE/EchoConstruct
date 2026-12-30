// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=b72da2cb85af fn=sp_b72da2cb85af
// @oracle set=A8C89188C3C7667D element=0 model=w04e live=1
// @target1 unit
// Combustion glow (blend 12, no maps, ps_A8C89188C3C7667D_e000_b72da2cb85af.ll): COLOR x (1.700, 0.1068, 0.2816),
// exposure-divided, faded in over 0.6-1.2 m and out over 8-50 m, then the perframe fog; a = sat(COLOR.a).
#include "body_rim_glow.hlsli"
float4 sp_b72da2cb85af(VSOut i, MaterialPass p) {
    const float3 to_eye = camera_pos - i.world;
    const float d = sqrt(dot(to_eye, to_eye));
    const float fade = (1.0f - saturate((d - 8.0f) * 0.02380952425301075f)) * saturate((d - 0.6000000238418579f) * 1.6666666269302368f);
    const float3 k = float3(1.7004289627075195f, 0.10684329271316528f, 0.28162676095962524f);
    return bpl_out(bpl_perframe_fog(i.vtxcol * k * bp_inv_exposure() * fade, d, i.world.y), saturate(i.vtxalpha));
}
