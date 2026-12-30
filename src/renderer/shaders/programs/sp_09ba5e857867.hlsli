// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=09ba5e857867 fn=sp_09ba5e857867
// @slots 23,20,21,24,26
// @oracle set=7D57B7825CC7B5E9 element=0 model=dynlit3 live=1
// Body 0bea750703's cutout permutation (ps_7D57B7825CC7B5E9_e000_09ba5e857867.ll): alpha = diffuse.a with the discard, no SV_Target1.
float4 sp_09ba5e857867(VSOut i, MaterialPass p) { return spd3_composite_detail_cutout(i, p, 0.25f); }
