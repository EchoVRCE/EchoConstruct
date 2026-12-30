// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=cbd1267fb26d fn=sp_cbd1267fb26d
// @slots 25
// @oracle set=443695FB94FB1A7F element=0 model=unlit live=1
// 60f385f26f55's program on ps_443695FB94FB1A7F_e000_cbd1267fb26d.ll (slots traced per sample site): its own glow and rim tints.
#include "body_rim_glow.hlsli"
float4 sp_cbd1267fb26d(VSOut i, MaterialPass p) {
    return spb_scroll_rim_glow(i, p, float3(0.000337383652f, 0.0830295607f, 0.200000003f),
                               float3(0.0823551863f, 7.75117636f, 10.6244688f));
}
