// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=49e6714bbee4 fn=sp_49e6714bbee4
// @slots 24,22,20,23,25
// @oracle set=88B8DC2CFF14279B element=0 model=dynlit3 live=1
// Body 0bea750703: sp_80c822dae49e's PS with its SGShaderInputs layout permuted (slots traced from the .ll).
float4 sp_49e6714bbee4(VSOut i, MaterialPass p) { return spd3_composite_detail(i, p); }
