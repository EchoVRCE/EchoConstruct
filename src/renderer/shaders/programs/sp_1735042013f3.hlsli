// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=1735042013f3 fn=sp_1735042013f3
// @slots 17,15
// @oracle set=13624CD1076EEBC3 element=0 model=w04e live=1
// @target1 unit
// Dyson's dome orange glow (blend 12), spb_rim_glow_masked. SV_Target1 is sat(1 + sat(...)) = 1.
#include "body_rim_glow.hlsli"
float4 sp_1735042013f3(VSOut i, MaterialPass p) { return spb_rim_glow_masked(i, p, false); }
