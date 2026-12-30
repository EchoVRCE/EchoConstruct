// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=62978f3c468f fn=sp_62978f3c468f
// @slots 30,26,27,29,31,33,34
// @oracle set=23D0ED9BB9069587 element=0 model=static live=1
// G-LIT-DECAL-LM-2T (body 61d4840622, the painted coat, cyan glow): sps_lm_static_coat.
float4 sp_62978f3c468f(VSOut i, MaterialPass p) { return sps_lm_static_coat(i, p, float3(0.045759201f, 0.350584388f, 0.361336112f)); }
