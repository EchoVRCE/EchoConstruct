// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=35883fa7272d fn=sp_35883fa7272d
// @slots 21
// @param 13 0 layer0.emissive.tint
// @param 14 1 layer0.emissive.tint
// @param 15 2 layer0.emissive.tint
// @param 16 0 layer0.emissive.intensity
// @param 104 0 emissivescale
// @oracle set=1777E9278358BB8A element=5 model=small3 live=1
// The disc's emissive piece (CR15FrisbeeCR material 2, skinned; ps_1777E9278358BB8A_e005_35883fa7272d.ll): layer0's
// emissive map (gTex2DArrayTable slice 0, :735) x tint x intensity x emissivescale (:741-747), then the per-frame
// fog (its ramp read at :1326, stored at :1364). The clustered-decal loop between is skipped and SV_Target1
// (velocity) is not modelled.
float4 sp_35883fa7272d(VSOut i, MaterialPass p) {
    const float3 tint = float3(bp_matparam(p, 52u), bp_matparam(p, 56u), bp_matparam(p, 60u));
    const float3 e = tint * (bp_matparam(p, 64u) * bp_matparam(p, 416u)) * bp_tex(p, 0u, i.uv).rgb;
    return float4(bpl_perframe_fog(e, length(camera_pos - i.world), i.world.y), 1.0f);
}
