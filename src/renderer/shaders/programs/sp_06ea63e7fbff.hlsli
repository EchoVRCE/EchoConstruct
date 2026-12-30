// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=06ea63e7fbff fn=sp_06ea63e7fbff
// @slots 17,18,15,16
// @param 0 0 k_alpha
// @param 1 0 layer0_emissive_intensity
// @oracle set=9B0B80A5ABBF7DA1 element=0 model=unlit live=1
// G-LIT-MP-1T, body 8edc17d2bf: a combat dynamic mesh's scrolling translucent emissive (body_unlit_scan.hlsli).
#include "body_unlit_scan.hlsli"
float4 sp_06ea63e7fbff(VSOut i, MaterialPass p) {
    return spb_unlit_scan(i, p, float2(0.133208513f, 0.227136597f), float3(0.400000006f, 0.0532834046f, 0.0908546373f), float3(4.88000011f, 2.10494089f, 2.61392999f));
}
