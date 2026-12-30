// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=c3b8140127a2 fn=sp_c3b8140127a2
// @slots 21,23,20,22,27,28,31,30,26
// @oracle set=0E527F2209A87C07 element=0 model=dynlit3 live=1
// G-LIT-DECAL-LM-VOL-REFL-2T body ba8bd86db5, a combat dynamic mesh: the composite surface under the BLEND.x colour-swatch
// paint (spl3_paint_surface, 217413668764's; :824-1000) lit by the dynamic volume template (spd3_volume_lit). Slots traced per
// sample site. The decal clusters stay empty in the oracle; not modelled: SV_Target1.
#include "body_layer_surfaces.hlsli"
float4 sp_c3b8140127a2(VSOut i, MaterialPass p) {
    const BplFrame f = bpl_frame(i);
    return spd3_volume_lit(i, f, spl3_paint_surface(i, p, f), float3(0.0f, 0.0f, 0.0f));
}
