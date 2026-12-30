// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=9db89e9f98c5 fn=sp_9db89e9f98c5
// @slots 12,13
// @oracle set=698D5AB307ADEE26 element=0 model=small3 live=1
// G-LIT-DECAL-REFL-2T body 3c10fea07c with two maps (ps_698D5AB307ADEE26_e000_9db89e9f98c5.ll:546-571, 1041-1093),
// gauss's backdrop dome: COLOR.rgb x k0 x map 0 plus map 1 at uv * (1, 25) x k1 x 0.51 sat(BLEND.x), unfogged,
// alpha 1. As in spu3_vertex_emissive_fog, the clustered-decal loop between is skipped and SV_Target1 (velocity) is
// not modelled. k 0 = base emissive, 1 = gradient emissive.
float4 sp_9db89e9f98c5(VSOut i, MaterialPass p) {
    const float3 base = i.vtxcol * float3(0.0392837562f, 0.133308917f, 0.517400682f) * bp_tex(p, 0u, i.uv).rgb;
    const float3 gradient = bp_tex(p, 1u, float2(i.uv.x, i.uv.y * 25.0f)).rgb * float3(0.329729557f, 0.573159575f, 0.708297908f);
    return float4(max(bp_emissive(gradient * (saturate(i.blend.x) * 0.50999999f) + base), 0.0f), 1.0f);
}
