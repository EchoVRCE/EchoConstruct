// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=04193250dfdd fn=sp_04193250dfdd
// @slots 15
// @oracle set=065C2A1FA56F0D37 element=0 model=unlit live=1
#include "body_unlit_rim.hlsli"
// body e992ce157c (ps_065C2A1FA56F0D37_e000_04193250dfdd.ll): the rim-lit emissive, spb_rim_emissive.
float4 sp_04193250dfdd(VSOut i, MaterialPass p) {
    return spb_rim_emissive(i, p, float3(0.566809654f, 0.0356144309f, 0.093875587f), float3(6.0f, 1.06064606f, 2.8917129f), 0.349000007f, 17.4309998f);
}
