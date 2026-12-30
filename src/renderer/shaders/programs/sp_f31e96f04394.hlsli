// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=f31e96f04394 fn=sp_f31e96f04394
// @slots 23,21,22,24
// @oracle set=8C3BD57E426FB40F element=0 model=volume live=1
// 02a793dfb862's spv_decal_composite_lit on ps_8C3BD57E426FB40F_e000_f31e96f04394.ll without the emissive map:
// the decals start from emissive 0 (:326-328). k 0 albedo, 1 specular, 2 components, 3 normals.
float4 sp_f31e96f04394(VSOut i, MaterialPass p) {
    return spv_decal_composite_lit(i, p, float3(0.0f, 0.0f, 0.0f));
}
