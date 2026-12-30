// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=c5234fb356ed fn=sp_c5234fb356ed
// @slots 16,17,18
// @param 0 0 layer1_rim_tint_color
// @param 1 1 layer1_rim_tint_color
// @param 2 2 layer1_rim_tint_color
// @param 4 0 layer2_rim_tint_color
// @param 5 1 layer2_rim_tint_color
// @param 6 2 layer2_rim_tint_color
// @oracle set=B10325C6E00FF575 element=0 model=unlit live=1
// The score volume: spb_w06u_rim_field, rims (0.748 r)^2.8 and r^5.2. (ps_B10325C6E00FF575_e000_c5234fb356ed.ll:432-735)
#include "body_w06u.hlsli"
float4 sp_c5234fb356ed(VSOut i, MaterialPass p) { return spb_w06u_rim_field(i, p, 0.748000026f, 2.79999995f, 5.19999981f); }
