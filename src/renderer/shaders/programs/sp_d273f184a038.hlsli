// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=d273f184a038 fn=sp_d273f184a038
// @slots 15
// @oracle set=89CE722FAE2469D3 element=0 model=unlit live=1
#include "body_unlit_rim.hlsli"
// 04193250dfdd's program on ps_89CE722FAE2469D3_e000_d273f184a038.ll (same slots): 0.566809654 -> 1.0, 0.0356144309 -> 0.00775103923, 0.093875587 -> 0.0802192166, 1.06064606 -> 0.851882994, 2.8917129 -> 0.138621047, 0.349000007 -> 0.218999997, 17.4309998 -> 16.3990002.
float4 sp_d273f184a038(VSOut i, MaterialPass p) {
    return spb_rim_emissive(i, p, float3(1.0f, 0.00775103923f, 0.0802192166f), float3(6.0f, 0.851882994f, 0.138621047f), 0.218999997f, 16.3990002f);
}
