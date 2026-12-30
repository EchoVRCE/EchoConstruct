// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=0599ffb542a9 fn=sp_0599ffb542a9
// @slots 27,28,29,26,31,34,35
// @oracle set=B8F1B87A70F3BED1 element=0 model=static live=1
// G-LIT-DECAL-LM-2T (body 5129fdcb63, the painted coat, dim red glow): sps_lm_static_coat.
float4 sp_0599ffb542a9(VSOut i, MaterialPass p) { return sps_lm_static_coat(i, p, float3(0.5f, 0.0934943929f, 0.0f)); }
