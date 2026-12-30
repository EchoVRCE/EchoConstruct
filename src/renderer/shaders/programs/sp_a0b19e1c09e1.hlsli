// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=a0b19e1c09e1 fn=sp_a0b19e1c09e1
// @slots 32,30,31,33,35
// @oracle set=2FD02D8666B7FFDB element=0 model=volume_static live=1
// G-LIT-DECAL-LM-VOL-2T, body 2c0d9001f8 (also B9163A8E6D16C87D element 0): sps_vol_static_detail on this PS's SGShaderInputs layout.
float4 sp_a0b19e1c09e1(VSOut i, MaterialPass p) { return sps_vol_static_detail(i, p); }
