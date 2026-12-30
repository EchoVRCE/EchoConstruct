// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=52c8b4628cd4 fn=sp_52c8b4628cd4
// @slots 20,21
// @param 0 0 layer0_emissive_intensity
// @param 1 0 layer1_emissive_intensity
// @oracle set=0FD3F86133572557 element=0 model=vlit live=1
// G-LIT-DECAL-LM-VOL-REFL-MP-2T body cc4af19f93, a combat dynamic mesh: 88ece5e96c's paint without COLOR (:812-831),
// its own tint and base albedo. The clustered decals over it, lit by its irradiance volume with lightmap AO. Not modelled: SV_Target1.
#include "body_volume_decal.hlsli"
float4 sp_52c8b4628cd4(VSOut i, MaterialPass p) { return spb_vlit_decal_paint_base(i, p, float3(1.0f, 0.246800616f, 0.0342301093f), float3(0.015996227f, 0.00518150534f, 0.00212469022f)); }
