// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=893f4c4be28b fn=sp_893f4c4be28b
// @slots 21,23,20,22,25
// @oracle set=2DA7494CD9E5F25F element=0 model=dynlit3 live=1
// Body 0bea750703: sp_80c822dae49e's PS with its SGShaderInputs layout permuted (slots traced from the .ll).
float4 sp_893f4c4be28b(VSOut i, MaterialPass p) { return spd3_composite_detail(i, p); }
