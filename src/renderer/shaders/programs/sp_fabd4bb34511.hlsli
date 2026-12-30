// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=fabd4bb34511 fn=sp_fabd4bb34511
// @slots 29,27,28,30
// @oracle set=8EE00456AB3D15E5 element=0 model=static live=1
// 2e77eec5c25c's surface at uv without its emissive map: spb_lm_static_plain_v2.
#include "body_lm_static_layers.hlsli"
float4 sp_fabd4bb34511(VSOut i, MaterialPass p) { return spb_lm_static_plain_v2(i, p); }
