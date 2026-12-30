// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=b0770a370c50 fn=sp_b0770a370c50
// @slots 31,30,33,32,34
// @oracle set=3414FCC6BDFA444F element=0 model=volume_static live=1
// Body 2c0d9001f8's cutout permutation (ps_3414FCC6BDFA444F_e000_b0770a370c50.ll): alpha = diffuse.a with the discard, no SV_Target1.
float4 sp_b0770a370c50(VSOut i, MaterialPass p) { return sps_vol_static_detail_cutout(i, p); }
