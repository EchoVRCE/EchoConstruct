// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=96fa185e7af4 fn=sp_96fa185e7af4
// @slots 33,30,31,32,37,34,26,29,35,38
// @oracle set=D94E84117968906D element=0 model=static live=1
#include "body_lm_static_layers.hlsli"
// G-LIT-DECAL-LM-2T body abc8d2e10e (ps_D94E84117968906D_e000_96fa185e7af4.ll): f4ad356829's two layers with the mask raised by 0.31
// before its saturate and the gain 1 / 0.65 (:909-913, recomputed identically at :982-986); slots traced per sample
// site. The decal clusters stay empty in the oracle: the decal term and its edits to the surface are not checked.
float4 sp_96fa185e7af4(VSOut i, MaterialPass p) {
    return spb_lm_static_blend2_raised(i, p, float2(1.0f, 0.25f), 0.310000002f, 1.53846157f);
}
