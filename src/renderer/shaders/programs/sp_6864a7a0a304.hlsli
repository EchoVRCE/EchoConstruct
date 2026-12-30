// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=6864a7a0a304 fn=sp_6864a7a0a304
// @slots 21
// @param 13 0 layer0.emissive.tint
// @param 14 1 layer0.emissive.tint
// @param 15 2 layer0.emissive.tint
// @param 16 0 layer0.emissive.intensity
// @param 104 0 emissivescale
// @oracle set=028AFDE1EE881C6E element=0 model=small3 live=1
// 35883fa7272d's emissive (ps_028AFDE1EE881C6E_e000_6864a7a0a304.ll) with each channel of the tint times the
// vertex COLOR (:21-23): layer0's
// emissive map (gTex2DArrayTable slice 0, :735) x tint x intensity x emissivescale (:741-747), then the per-frame
// fog (its ramp read at :1326, stored at :1364). The clustered-decal loop between is skipped and SV_Target1
// (velocity) is not modelled.
float4 sp_6864a7a0a304(VSOut i, MaterialPass p) {
    const float3 tint = float3(bp_matparam(p, 52u), bp_matparam(p, 56u), bp_matparam(p, 60u)) * i.vtxcol;
    const float3 e = tint * (bp_matparam(p, 64u) * bp_matparam(p, 416u)) * bp_tex(p, 0u, i.uv).rgb;
    return float4(bpl_perframe_fog(e, length(camera_pos - i.world), i.world.y), 1.0f);
}
