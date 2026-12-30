// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=cb4bc8bb0f09 fn=sp_cb4bc8bb0f09
// @slots 27,29,28,26,31
// @oracle set=BAE463952CB82125 element=0 model=static live=1
// 89ef13630939's code on its own SGShaderInputs layout (normals +104, diffuse +108, components +112, specular +116,
// wave normal +124): sps_lm_static_detail.
float4 sp_cb4bc8bb0f09(VSOut i, MaterialPass p) { return sps_lm_static_detail(i, p); }
