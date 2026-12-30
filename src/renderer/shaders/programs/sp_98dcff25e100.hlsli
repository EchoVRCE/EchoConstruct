// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=98dcff25e100 fn=sp_98dcff25e100
// @slots 21
// @oracle set=38FD1024DE5E90DD element=0 model=unlit live=1
#include "body_unlit_rim.hlsli"
// body e992ce157c (ps_38FD1024DE5E90DD_e000_98dcff25e100.ll): the rim-lit emissive, spb_rim_emissive.
float4 sp_98dcff25e100(VSOut i, MaterialPass p) {
    return spb_rim_emissive(i, p, float3(1.70042896f, 0.0567390472f, 0.180094272f), float3(6.0f, 0.851882994f, 2.09318995f), 0.25f, 17.4309998f);
}
