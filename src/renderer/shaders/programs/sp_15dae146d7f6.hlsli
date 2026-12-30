// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=15dae146d7f6 fn=sp_15dae146d7f6
// @slots 29,31,33,30,34
// @oracle set=C1C169C26A1FFCC5 element=0 model=volume_static live=1
// G-LIT-DECAL-LM-VOL-2T, body 2c0d9001f8: sps_vol_static_detail on this PS's SGShaderInputs layout.
float4 sp_15dae146d7f6(VSOut i, MaterialPass p) { return sps_vol_static_detail(i, p); }
