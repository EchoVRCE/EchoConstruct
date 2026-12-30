// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=72293cacbc0c fn=sp_72293cacbc0c
// @slots 20,21
// @param 0 0 layer0_emissive_intensity
// @oracle set=3CD356DA55A77727 element=0 model=dynlit3 live=1
// The capture meter (ps_3CD356DA55A77727_e000_72293cacbc0c.ll): spd3_flat_emissive_cutout at (4 u, v), the emissive x
// layer0_emissive_intensity. k 0 = ui_mpl_capture_meter_nml, 1 = ui_mp_capture_meter_ref_clr.
float4 sp_72293cacbc0c(VSOut i, MaterialPass p) {
    return spd3_flat_emissive_cutout(i, p, float2(4.0f, 1.0f), bp_matparam(p, 0u), 0.0242408253f, 0.157378733f, 0.248999998f, 0.166999996f);
}
