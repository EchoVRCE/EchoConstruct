// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=c21a9ecb7c40 fn=sp_c21a9ecb7c40
// @slots 25
// @oracle set=939BB481C2AFFEFB element=0 model=unlit live=1
// 60f385f26f55's program on ps_939BB481C2AFFEFB_e000_c21a9ecb7c40.ll (slots traced per sample site): same constants.
#include "body_rim_glow.hlsli"
float4 sp_c21a9ecb7c40(VSOut i, MaterialPass p) {
    return spb_scroll_rim_glow(i, p, float3(0.200000003f, 0.0409421101f, 0.00286210212f),
                               float3(15.0f, 2.08533525f, 0.12559554f));
}
