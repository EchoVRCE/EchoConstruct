// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=7508ae837427 fn=sp_7508ae837427
// @slots 24
// @oracle set=C4DD4BF5670CECF7 element=0 model=unlit live=1
#include "body_unlit_rim.hlsli"
// 604dd0e7335b's program on ps_C4DD4BF5670CECF7_e000_7508ae837427.ll (same slots): 0.00581872649 -> 1.0, 0.0566809662 -> 0.00775103923, 0.00802192185 -> 0.0802192166, 0.0420902856 -> 6.0, 0.450541526 -> 0.851882994, 0.880999982 -> 0.138621047, 0.349000007 -> 0.218999997, 17.4309998 -> 16.3990002.
float4 sp_7508ae837427(VSOut i, MaterialPass p) {
    return spb_rim_emissive(i, p, float3(1.0f, 0.00775103923f, 0.0802192166f), float3(6.0f, 0.851882994f, 0.138621047f), 0.218999997f, 16.3990002f);
}
