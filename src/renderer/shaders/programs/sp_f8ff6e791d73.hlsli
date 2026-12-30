// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=f8ff6e791d73 fn=sp_f8ff6e791d73
// @slots 21,21,22
// @param 0 0 layer0_emissive_intensity
// @oracle set=01897D7B7DCFAE8F element=0 model=volume live=1
// 6a47fff0f1d3's swatch on ps_01897D7B7DCFAE8F_e000_f8ff6e791d73.ll with 6d7f17061783's literals and a glow
// layer0_emissive_intensity x (1, 0.2349, 0.3838) faded out from 40 to 50 m (:852-865).
float4 sp_f8ff6e791d73(VSOut i, MaterialPass p) {
    const float fade = 1.0f - saturate((bpl_frame(i).dist - 40.0f) * 0.100000001f);
    const float e = bp_matparam(p, 0u);
    return spv_swatch_decal_lit_e(i, p, float3(0.0638995022f, 0.0638995022f, 0.0638995022f), 0.319999993f, 0.521472275f, 0.212099999f, 0.211500004f,
                                  float3(e, e * 0.234895214f, e * 0.383774906f) * fade);
}
