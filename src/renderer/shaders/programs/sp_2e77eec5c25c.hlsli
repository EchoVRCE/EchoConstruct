// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=2e77eec5c25c fn=sp_2e77eec5c25c
// @slots 30,28,27,29,32
// @oracle set=3E5F87557143EAD1 element=0 model=static live=1
#include "body_lm_static_layers.hlsli"
// 9ab9c79b2b5c's spb_lm_static_emissive_v2 on ps_3E5F87557143EAD1_e000_2e77eec5c25c.ll without the intensity *
// tint^2.2 factor (the stock reads no matparamcb). The decal clusters stay empty in the oracle.
float4 sp_2e77eec5c25c(VSOut i, MaterialPass p) { return spb_lm_static_emissive_v2_k(i, p, false); }
