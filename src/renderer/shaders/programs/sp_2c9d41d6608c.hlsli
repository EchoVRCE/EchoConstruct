// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=2c9d41d6608c fn=sp_2c9d41d6608c
// @slots 30,32,29,31,34
// @oracle set=88834691F569B3DF element=0 model=volume_static live=1
// G-LIT-DECAL-LM-VOL-2T, body 2c0d9001f8: sps_vol_static_detail on this PS's SGShaderInputs layout.
float4 sp_2c9d41d6608c(VSOut i, MaterialPass p) { return sps_vol_static_detail(i, p); }
