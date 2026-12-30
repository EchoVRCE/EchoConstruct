// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=bedab6d3ed96 fn=sp_bedab6d3ed96
// @slots 15,16
// @param 0 0 layer0_emissive_tint_color
// @param 1 1 layer0_emissive_tint_color
// @param 2 2 layer0_emissive_tint_color
// @param 3 3 layer0_emissive_tint_color
// @oracle set=A56E7230806092F5 element=0 model=unlit live=1
// A distorted, tinted unlit map: spb_w06u_distorted_tinted. (ps_A56E7230806092F5_e000_bedab6d3ed96.ll:364-462)
#include "body_w06u.hlsli"
float4 sp_bedab6d3ed96(VSOut i, MaterialPass p) { return spb_w06u_distorted_tinted(i, p); }
