// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=37be60a3c149 fn=sp_37be60a3c149
// @slots 17,15
// @oracle set=97ECFF4696E936EB element=0 model=w04e live=1
// @target1 unit
// Dyson's dome orange glow (blend 12), spb_rim_glow_masked with the rim and orange faded out over 4-16 m.
#include "body_rim_glow.hlsli"
float4 sp_37be60a3c149(VSOut i, MaterialPass p) { return spb_rim_glow_masked(i, p, true); }
