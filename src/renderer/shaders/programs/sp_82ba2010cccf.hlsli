// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=82ba2010cccf fn=sp_82ba2010cccf
// @slots 24,21,22,23,26,27,31,30,25
// @oracle set=DA7202293B98C117 element=0 model=dynlit3 live=1
// G-LIT-DECAL-LM-VOL-REFL-2T body ba8bd86db5, a combat dynamic mesh: the composite surface under the BLEND.x colour-swatch
// paint (spl3_paint_surface, 217413668764's; :824-1000) lit by the dynamic volume template (spd3_volume_lit). Slots traced per
// sample site. The decal clusters stay empty in the oracle; not modelled: SV_Target1.
#include "body_layer_surfaces.hlsli"
float4 sp_82ba2010cccf(VSOut i, MaterialPass p) {
    const BplFrame f = bpl_frame(i);
    return spd3_volume_lit(i, f, spl3_paint_surface(i, p, f), float3(0.0f, 0.0f, 0.0f));
}
