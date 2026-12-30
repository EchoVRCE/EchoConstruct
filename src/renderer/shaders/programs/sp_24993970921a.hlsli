// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=24993970921a fn=sp_24993970921a
// @slots 21,22,20
// @oracle set=357B8569247ED54B element=0 model=volume live=1
// 7a4537aba7's swatch decal without the perframe fog (ps_357B8569247ED54B_e000_24993970921a.ll): spv_swatch_decal_lit_f
// with 6a47fff0f1d3's literals but a per-channel albedo scale (:307-309) and an
// emissive (the decal loop's initial values, :1163-1172).
float4 sp_24993970921a(VSOut i, MaterialPass p) {
    return spv_swatch_decal_lit_f(i, p, float3(8.13736369e-06f, 7.99898226e-06f, 8.13736369e-06f), 0.119999997f,
                                  float3(0.0307134967f, 0.0382042751f, 0.0437351838f), 0.95599997f, 0.00820000004f,
                                  float3(0.00153880718f, 0.00198149611f, 0.00231035077f), false);
}
