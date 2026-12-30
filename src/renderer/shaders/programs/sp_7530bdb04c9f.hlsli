// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=7530bdb04c9f fn=sp_7530bdb04c9f
// @slots 20,24,23,21,25
// @oracle set=93EA8074C5B5FBD7 element=0 model=dynlit3 live=1
// Body 0bea750703: sp_80c822dae49e's PS with its SGShaderInputs layout permuted (slots traced from the .ll).
float4 sp_7530bdb04c9f(VSOut i, MaterialPass p) { return spd3_composite_detail(i, p); }
