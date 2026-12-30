// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=5ea007bc619d fn=sp_5ea007bc619d
// @slots 18
// @param 13 0 layer0.emissive.tint
// @param 14 1 layer0.emissive.tint
// @param 15 2 layer0.emissive.tint
// @param 16 0 layer0.emissive.intensity
// @param 104 0 emissivescale
// @oracle set=2529E3266E9B864C element=14 model=sgfwd live=1
// Layer 0's emissive map x COLOR.rgb, alpha 1: spb_sgfwd_emissive. (ps_2529E3266E9B864C_e014_5ea007bc619d.ll:309-355)
#include "body_sgfwd.hlsli"
float4 sp_5ea007bc619d(VSOut i, MaterialPass p) { return spb_sgfwd_emissive(i, p, true, false); }
