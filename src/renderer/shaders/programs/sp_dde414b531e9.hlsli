// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=dde414b531e9 fn=sp_dde414b531e9
// @slots 19,18
// @param 0 0 layer1_emissive_map_voffset
// @param 1 0 layer1_emissive_intensity
// @oracle set=C4C691E8182BB68B element=0 model=vlit live=1
// G-LIT-LM-VOL-REFL-MP-1T, body 0dc0f0ffbf: a combat dynamic mesh's translucent emissive, lit by its irradiance
// volume (body_volume_blend.hlsli). Not modelled: SV_Target1.
#include "body_volume_blend.hlsli"
float4 sp_dde414b531e9(VSOut i, MaterialPass p) { return spb_vlit_blend_emissive(i, p, float2(0.246800616f, 0.0342301093f)); }
