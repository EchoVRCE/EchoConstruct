// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=1003251956d3 fn=sp_1003251956d3
// @held per-draw render sanity, mpl_combat_fission a1-a4/a6: draws 27/29 (material b149cb9cf8b7a9c3) are 82-100 % black where the generic shading is not. The oracle passes; the stock rgb is a dark constant teal (<= 0.11) under a flipbook alpha, so the look rests on the draw's blend state, which the preview has not verified for this class
// @slots 10,11,9
// @param 0 0 layer0_albedo_map_uoffset
// @oracle set=98452AB7FFA679CA element=0 model=unlit live=1
// G-LIT-MP-1T body b66c22e34c: 5c7fdd7439d6's code on SGShaderInputs slots 9-11 (body_w07_unlit.hlsli).
#include "body_w07_unlit.hlsli"
float4 sp_1003251956d3(VSOut i, MaterialPass p) { return spb_w07_flipbook(i, p); }
