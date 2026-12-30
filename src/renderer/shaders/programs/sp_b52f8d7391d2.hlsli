// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=b52f8d7391d2 fn=sp_b52f8d7391d2
// @slots 18
// @param 13 0 layer0.emissive.tint
// @param 14 1 layer0.emissive.tint
// @param 15 2 layer0.emissive.tint
// @param 16 0 layer0.emissive.intensity
// @param 102 0 opacityscale
// @param 104 0 emissivescale
// @oracle set=1DCB4227D24F26D6 element=0 model=sgfwd live=1
// Layer 0's emissive map, alpha opacityscale x the map's alpha: spb_sgfwd_emissive. (ps_1DCB4227D24F26D6_e000_b52f8d7391d2.ll:310-352)
#include "body_sgfwd.hlsli"
float4 sp_b52f8d7391d2(VSOut i, MaterialPass p) { return spb_sgfwd_emissive(i, p, false, true); }
