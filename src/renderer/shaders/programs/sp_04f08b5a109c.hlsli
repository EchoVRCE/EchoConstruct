// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=04f08b5a109c fn=sp_04f08b5a109c
// @slots 21,24,22,20,26,25
// @oracle set=2307DB4229A54D75 element=0 model=dynlit3 live=1
// 2e463ee2afa7's composite detail surface on ps_2307DB4229A54D75_e000_04f08b5a109c.ll with a detail albedo map
// (k 5, at uv / 2) x 0.08 taken off the albedo (:308-330). Slots traced per sample site.
float4 sp_04f08b5a109c(VSOut i, MaterialPass p) { return spd3_composite_detail_albedo(i, p, 0.0799999982f); }
