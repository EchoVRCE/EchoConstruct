// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=30a4dfcde553 fn=sp_30a4dfcde553
// @slots 32,30,29,33,35
// @oracle set=266DC02F8BB05FF9 element=0 model=volume_static live=1
// G-LIT-DECAL-LM-VOL-2T, body 2c0d9001f8 (also DE1EA07445B12BB7 element 0): sps_vol_static_detail on this PS's SGShaderInputs layout.
float4 sp_30a4dfcde553(VSOut i, MaterialPass p) { return sps_vol_static_detail(i, p); }
