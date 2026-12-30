// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=9e9f4dcb1f9a fn=sp_9e9f4dcb1f9a
// @slots 26,35,33,27,37,29,32,30,28,38,41,42
// @oracle set=4D2D70044E35E583 element=0 model=static live=1
// 0f3334963a85's program on ps_4D2D70044E35E583_e000_9e9f4dcb1f9a.ll (slots traced per sample site): the layer1 mask at uv * (1, 0.25)
// (:259), raised by 0.31 with gain 1.53846157 (:384-388), and the glow (1, 0.234895214, 0.383774906) (:492-493).
float4 sp_9e9f4dcb1f9a(VSOut i, MaterialPass p) { return spl3_lm_static_blend3_glow_k(i, p, float3(1.0f, 0.234895214f, 0.383774906f), float2(1.0f, 0.25f), 0.310000002f, 1.53846157f); }
