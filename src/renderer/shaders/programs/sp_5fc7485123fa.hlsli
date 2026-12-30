// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=5fc7485123fa fn=sp_5fc7485123fa
// @slots 26,29,30,27,31,33,34
// @oracle set=4F08A4FB2FF4F9A1 element=0 model=static live=1
// G-LIT-DECAL-LM-2T (body f5ba039377, the painted coat, cyan-white glow): sps_lm_static_coat.
float4 sp_5fc7485123fa(VSOut i, MaterialPass p) { return sps_lm_static_coat(i, p, float3(0.0891932845f, 1.0f, 1.0f)); }
