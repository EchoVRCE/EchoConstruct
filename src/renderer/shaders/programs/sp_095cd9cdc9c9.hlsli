// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=095cd9cdc9c9 fn=sp_095cd9cdc9c9
// @slots 22,24,20,21
// @oracle set=2226DFF7717FA78F element=0 model=volume live=1
// f31e96f04394's program on ps_2226DFF7717FA78F_e000_095cd9cdc9c9.ll (slots traced per sample site): same constants.
float4 sp_095cd9cdc9c9(VSOut i, MaterialPass p) {
    return spv_decal_composite_lit_k(i, p, float3(0.0f, 0.0f, 0.0f), 0.0599999987f);
}
