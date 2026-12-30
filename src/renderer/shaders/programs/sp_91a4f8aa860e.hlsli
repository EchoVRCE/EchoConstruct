// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=91a4f8aa860e fn=sp_91a4f8aa860e
// @slots 28,29,21,27,35,32,31,34,33,37,23,25,30,24
// @oracle set=62FA999A703F5E67 element=0 model=dynlit3 live=1
// 72f9398489c5's volume lighting on f47fa3612437's three composite layers (ps_62FA999A703F5E67_e000_91a4f8aa860e.ll
// :849-1234): one mask at uv * (0.5, 0.125) weighs layer1 by BLEND.x and layer2 by BLEND.y (x 4/3), every normal
// detailed by the wave map. No COLOR input and no glow (the emissive phis are 0, :1302-1304, :2151-2153).
#include "body_layer_surfaces.hlsli"
float4 sp_91a4f8aa860e(VSOut i, MaterialPass p) {
    const BplFrame f = bpl_frame(i);
    const BplSurface s = spb_blend3_layers_surface(i, p, f);
    return float4(spd3_volume_radiance_instance(i, f, s, 0.0f, true), 1.0f);
}
