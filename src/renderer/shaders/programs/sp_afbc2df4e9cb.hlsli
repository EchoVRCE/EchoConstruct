// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=afbc2df4e9cb fn=sp_afbc2df4e9cb
// @slots 30,27,28,29,31,34,35
// @oracle set=0E54B2357B8502DD element=0 model=static live=1
// G-LIT-DECAL-LM-2T (body 0b5d95fdfc, the painted coat, orange glow): sps_lm_static_coat.
float4 sp_afbc2df4e9cb(VSOut i, MaterialPass p) { return sps_lm_static_coat(i, p, float3(1.0f, 0.186988786f, 0.0f)); }
