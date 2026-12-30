// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=22ef2901ba6c fn=sp_22ef2901ba6c
// @slots 20,21
// @oracle set=D2DB347491BF8B5D element=0 model=dynlit3 live=1
// The capture triangle (ps_D2DB347491BF8B5D_e000_22ef2901ba6c.ll): spd3_flat_emissive_cutout at uv, no intensity
// param. k 0 = ui_mpl_capture_nml, 1 = ui_mp_capture_geo_triangle_ref_clr.
float4 sp_22ef2901ba6c(VSOut i, MaterialPass p) {
    return spd3_flat_emissive_cutout(i, p, float2(1.0f, 1.0f), 1.0f, 0.0242408253f, 0.15712592f, 0.248600006f, 0.166600004f);
}
