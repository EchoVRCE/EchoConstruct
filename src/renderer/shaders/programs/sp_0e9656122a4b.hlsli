// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=0e9656122a4b fn=sp_0e9656122a4b
// @slots 27,24,25,26,31,28,20,23,29,32
// @oracle set=ABC9674D076821BD element=0 model=dynlit3 live=1
// G-LIT-DECAL-LM-VOL-REFL-2T body ddd1a23f2d, a combat dynamic mesh: abc8d2e10e's two composite layers (mask at (u, v / 4)
// raised by 0.31, gain 1 / 0.65; :826-1022) lit by the dynamic volume template (spd3_volume_lit, 80c822dae49e). Slots traced
// per sample site. The decal clusters stay empty in the oracle; not modelled: SV_Target1.
#include "body_layer_surfaces.hlsli"
float4 sp_0e9656122a4b(VSOut i, MaterialPass p) {
    const BplFrame f = bpl_frame(i);
    return spd3_volume_lit(i, f, spb_blend2_surface(i, p, f, float2(1.0f, 0.25f), 0.310000002f, 1.53846157f), float3(0.0f, 0.0f, 0.0f));
}
