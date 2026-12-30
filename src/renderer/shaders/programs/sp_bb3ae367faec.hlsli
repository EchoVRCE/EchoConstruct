// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=bb3ae367faec fn=sp_bb3ae367faec
// @slots 28,30,26,29,37,32,27,34,31,38
// @oracle set=2642D357D54742F5 element=0 model=static live=1
#include "body_lm_static_layers.hlsli"
// G-LIT-DECAL-LM-2T body abc8d2e10e (ps_2642D357D54742F5_e000_bb3ae367faec.ll): f4ad356829's two layers with the mask raised by 0.31
// before its saturate and the gain 1 / 0.65 (:909-913, recomputed identically at :982-986); slots traced per sample
// site. The decal clusters stay empty in the oracle: the decal term and its edits to the surface are not checked.
float4 sp_bb3ae367faec(VSOut i, MaterialPass p) {
    return spb_lm_static_blend2_raised(i, p, float2(1.0f, 0.25f), 0.310000002f, 1.53846157f);
}
