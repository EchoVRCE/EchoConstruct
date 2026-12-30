// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=858fcbf58bc5 fn=sp_858fcbf58bc5
// @slots 22,24,20,21,25
// @oracle set=54CE4597362A5E3D element=0 model=dynlit3 live=1
// Body 0bea750703's cutout permutation (ps_54CE4597362A5E3D_e000_858fcbf58bc5.ll): alpha = diffuse.a with the discard, no SV_Target1.
float4 sp_858fcbf58bc5(VSOut i, MaterialPass p) { return spd3_composite_detail_cutout(i, p, 1.0f); }
