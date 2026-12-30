// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=60f385f26f55 fn=sp_60f385f26f55
// @slots 22
// @oracle set=0161DAA5FCBF9F7D element=0 model=unlit live=1
// Scrolling rim glow (fission cargobay): spb_scroll_rim_glow.
#include "body_rim_glow.hlsli"
float4 sp_60f385f26f55(VSOut i, MaterialPass p) {
    return spb_scroll_rim_glow(i, p, float3(0.200000003f, 0.0409421101f, 0.00286210212f),
                               float3(15.0f, 2.08533525f, 0.12559554f));
}
