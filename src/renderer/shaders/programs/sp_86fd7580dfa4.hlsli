// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=86fd7580dfa4 fn=sp_86fd7580dfa4
// @oracle set=0DAD304DC3410F53 element=0 model=w04e live=1
// @target1 unit
// Dyson's dome rim glow (blend 12), spb_rim_glow_vtx faded out over 8-50 m.
#include "body_rim_glow.hlsli"
float4 sp_86fd7580dfa4(VSOut i, MaterialPass p) { return spb_rim_glow_vtx(i, 8.0f, 0.0238095243f, false, float3(0.0f, 6.71807098f, 9.1809845f),
                                                                    float3(0.0f, 1.22947848f, 1.8361969f)); }
