// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=28a4246a815d fn=sp_28a4246a815d
// @slots 23,21,24,22,26
// @oracle set=0F92338F5C0FF3EF element=0 model=dynlit3 live=1
// 2e463ee2afa7's program on ps_0F92338F5C0FF3EF_e000_28a4246a815d.ll (slots traced per sample site): the detail map at uv, not uv / 2
// (:215-216 gone), and of strength 0.03 (0.06 x - 0.03, :242-246).
float4 sp_28a4246a815d(VSOut i, MaterialPass p) { return spd3_composite_detail_k(i, p, 1.0f, 0.0299999993f); }
