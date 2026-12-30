// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=c4ad17efe3a2 fn=sp_c4ad17efe3a2
// @slots 15
// @oracle set=2755918DC4AF3975 element=0 model=unlit live=1
#include "body_unlit_rim.hlsli"
// 604dd0e7335b's program on ps_2755918DC4AF3975_e000_c4ad17efe3a2.ll (slots traced per sample site): 0.00581872649 -> 0.0289911907, 0.0566809662 -> 0.358653933, 0.00802192185 -> 1.0, 0.0420902856 -> 0.119506329, 0.450541526 -> 2.58804202, 0.880999982 -> 6.0, 0.349000007 -> 0.218999997, 17.4309998 -> 16.3990002.
float4 sp_c4ad17efe3a2(VSOut i, MaterialPass p) {
    return spb_rim_emissive(i, p, float3(0.0289911907f, 0.358653933f, 1.0f), float3(0.119506329f, 2.58804202f, 6.0f), 0.218999997f, 16.3990002f);
}
