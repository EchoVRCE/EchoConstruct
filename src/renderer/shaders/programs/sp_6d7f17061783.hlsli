// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=6d7f17061783 fn=sp_6d7f17061783
// @slots 21,21,22
// @param 0 0 layer0_emissive_intensity
// @oracle set=8220594C3B1F70E3 element=0 model=volume live=1
// 6a47fff0f1d3's swatch on ps_8220594C3B1F70E3_e000_6d7f17061783.ll with its own literals, the colour
// map as the specular map too, and emissive = layer0_emissive_intensity x (0.00143, 0.502, 1) (:852-858).
float4 sp_6d7f17061783(VSOut i, MaterialPass p) {
    const float e = bp_matparam(p, 0u);
    return spv_swatch_decal_lit_e(i, p, float3(0.0638995022f, 0.0638995022f, 0.0638995022f), 0.319999993f, 0.521472275f, 0.212099999f, 0.211500004f,
                                  float3(e * 0.00143310975f, e * 0.502061307f, e));
}
