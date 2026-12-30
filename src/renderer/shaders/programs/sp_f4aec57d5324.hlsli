// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=f4aec57d5324 fn=sp_f4aec57d5324
// @slots 21,21,22
// @oracle set=393ACD919AFB42B5 element=0 model=volume live=1
// 6a47fff0f1d3's swatch on ps_393ACD919AFB42B5_e000_f4aec57d5324.ll with 6d7f17061783's literals and a glow
// (1, 0.2349, 0.3838) faded in from 2 to 5 m and out from 30 to 35 m (:833-843); no matparamcb read.
float4 sp_f4aec57d5324(VSOut i, MaterialPass p) {
    const float d = bpl_frame(i).dist;
    const float fade = (1.0f - saturate((d - 30.0f) * 0.200000003f)) * saturate((d - 2.0f) * 0.333333343f);
    return spv_swatch_decal_lit_e(i, p, float3(0.0638995022f, 0.0638995022f, 0.0638995022f), 0.319999993f, 0.521472275f, 0.212099999f, 0.211500004f,
                                  float3(1.0f, 0.234895214f, 0.383774906f) * fade);
}
