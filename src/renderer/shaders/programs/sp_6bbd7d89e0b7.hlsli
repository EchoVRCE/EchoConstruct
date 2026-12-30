// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=6bbd7d89e0b7 fn=sp_6bbd7d89e0b7
// @slots 31,29,32,30,34
// @oracle set=39AE5C4C9E107C7D element=0 model=volume_static live=1
// G-LIT-DECAL-LM-VOL-2T, body 2c0d9001f8: sps_vol_static_detail on this PS's SGShaderInputs layout.
float4 sp_6bbd7d89e0b7(VSOut i, MaterialPass p) { return sps_vol_static_detail(i, p); }
