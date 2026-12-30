// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=dd01afb5a491 fn=sp_dd01afb5a491
// @slots 30,29,32,31,36,34,35,26,33,39,40,41
// @oracle set=C1479F0043827791 element=0 model=static live=1
// c72e102c641d on its own SGShaderInputs layout (all 12 maps permuted): spl3_lm_static_blend3.
float4 sp_dd01afb5a491(VSOut i, MaterialPass p) { return spl3_lm_static_blend3(i, p); }
