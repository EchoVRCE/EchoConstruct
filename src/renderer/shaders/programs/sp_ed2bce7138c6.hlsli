// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=ed2bce7138c6 fn=sp_ed2bce7138c6
// @oracle set=7521A42FC7447719 element=0 model=volume live=1
//
// ps_7521A42FC7447719_e000_ed2bce7138c6.ll (also 59638276E66CC97B element 0): a dynamic mesh lit by its irradiance
// volume. It samples no material texture: the surface starts as constants (albedo 0, F0 0, roughness sqrt(0.2),
// emissive (0, 0, 1)) that only the clustered decals overwrite, so the volume's diffuse and specular reach the
// output where a decal writes albedo or F0. No reflection probe, no runtime light. SV_Target1 (velocity) is not
// modelled. Its body is body_decal_volume.hlsli's.

#include "body_decal_volume.hlsli"
float4 sp_ed2bce7138c6(VSOut i, MaterialPass p) { return spb_decal_volume(i, float3(0.0f, 0.0f, 1.0f)); }   // (pow(0, 2.2), pow(0, 2.2), 1) :128-130
