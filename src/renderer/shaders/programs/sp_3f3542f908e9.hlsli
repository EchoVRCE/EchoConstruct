// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=3f3542f908e9 fn=sp_3f3542f908e9
// @slots 22,24,20,23,25,28,29
// @oracle set=219522002E05ED05 element=0 model=dynlit3 live=1
#include "body_w04d_volume_static.hlsli"
// The three-layer glow (ps_219522002E05ED05_e000_3f3542f908e9.ll), the dynamic permutation (reflectioncb's probe and light mask). k 0-3 = layer0 composite diffuse,
// specular, components, normals; 4 = cmn_variation_paint_a_wave_nml; 5 = mpl_cbt_plastic_a_tile_dots_hgt; 6 = cyn_color_swatch_nml.
float4 sp_3f3542f908e9(VSOut i, MaterialPass p) {
    return spb_w04d_vol_layer_glow3(i, p, true, float3(1.0f, 0.186988786f, 0.0f), float3(0.045759201f, 0.350584388f, 0.361336112f),
                                    float3(1.0f, 0.234895214f, 0.383774906f));
}
