// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=61fb3a545d89 fn=sp_61fb3a545d89
// @slots 15
// @param 0 0 k_alpha
// @param 1 0 layer0_emissive_intensity
// @oracle set=D5E91BF4EE6269C3 element=0 model=unlit live=1
// A tinted unlit map under a material alpha: spb_w06u_alpha_tinted.
#include "body_w06u.hlsli"
float4 sp_61fb3a545d89(VSOut i, MaterialPass p) { return spb_w06u_alpha_tinted(i, p); }
