// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=6dd8fef7d14e fn=sp_6dd8fef7d14e
// @slots 23,21,20,22,26
// @oracle set=8A89F18C221563FD element=0 model=dynlit3 live=1
// Body 0bea750703's cutout permutation (ps_8A89F18C221563FD_e000_6dd8fef7d14e.ll): alpha = diffuse.a with the discard, no SV_Target1.
float4 sp_6dd8fef7d14e(VSOut i, MaterialPass p) { return spd3_composite_detail_cutout(i, p, 0.25f); }
