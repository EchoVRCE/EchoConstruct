// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=6fa4b5da5a7a fn=sp_6fa4b5da5a7a
// @slots 21
// @oracle set=426FB961F5F88967 element=0 model=unlit live=1
#include "body_unlit_rim.hlsli"
// body e992ce157c (ps_426FB961F5F88967_e000_6fa4b5da5a7a.ll): the rim-lit emissive, spb_rim_emissive.
float4 sp_6fa4b5da5a7a(VSOut i, MaterialPass p) {
    return spb_rim_emissive(i, p, float3(0.00581872649f, 0.0566809662f, 0.00802192185f), float3(0.0420902856f, 0.450541526f, 0.880999982f), 0.349000007f, 17.4309998f);
}
