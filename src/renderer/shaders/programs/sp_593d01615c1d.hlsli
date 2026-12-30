// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=593d01615c1d fn=sp_593d01615c1d
// @slots 20,17,18,19
// @param 0 0 layer0_emissive_tint_color
// @param 1 1 layer0_emissive_tint_color
// @param 2 2 layer0_emissive_tint_color
// @param 3 3 layer0_emissive_tint_color
// @oracle set=44A376F25F515C2F element=0 model=vlit live=1
// @target1 computed
// G-LIT-LM-VOL-REFL-MP-2T glass (dyson's dome and panes, ps_44A376F25F515C2F_e000_593d01615c1d.ll:700-810), all maps at
// uv * (1, 2): the volume-lit shell of body_w06v with a normal map (k 0), no albedo, F0 = map 2 x 0.04437 at roughness
// 0.1567, and an emissive of COLOR x 2.104 x map 1 x pow(tint.rgb, 2.2). Alpha = sat(COLOR.a pow(map 1.a, 2.2)
// pow(tint.a, 2.2)). No fog. SV_Target1 = sat(map 3.rgb): what is behind shows through tinted by that map.
#include "body_w06v.hlsli"
float4 sp_593d01615c1d(VSOut i, MaterialPass p) {
    return spb_w06v_glass(i, p, float2(1.0f, 2.0f), 0.0443742312f, 0.156700000f, 2.10400009f, false);
}
