// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=d7e18a37093e fn=sp_d7e18a37093e
// @slots 13
// @param 13 0 layer0.emissive.tint
// @param 14 1 layer0.emissive.tint
// @param 15 2 layer0.emissive.tint
// @param 16 0 layer0.emissive.intensity
// @param 104 0 emissivescale
// @oracle set=61D0FA0F86B82E7C element=2 model=sgfwd live=1
// Layer 0's emissive map x tint x intensity x emissivescale, alpha 1: spb_sgfwd_emissive. (ps_61D0FA0F86B82E7C_e002_d7e18a37093e.ll:365-502)
#include "body_sgfwd.hlsli"
float4 sp_d7e18a37093e(VSOut i, MaterialPass p) { return spb_sgfwd_emissive(i, p, false, false); }
