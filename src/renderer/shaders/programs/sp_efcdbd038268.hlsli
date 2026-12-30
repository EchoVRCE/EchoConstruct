// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=efcdbd038268 fn=sp_efcdbd038268
// @slots 18,19,20,22,23
// @param 12 0 layer0.basecolor.tint
// @param 13 1 layer0.basecolor.tint
// @param 14 2 layer0.basecolor.tint
// @param 15 0 layer0.basecolor.intensity
// @param 32 0 layer0.specular.metallicoffset
// @param 33 0 layer0.specular.sqrtroughness
// @param 34 0 layer0.specular.basecolortintoffset
// @param 35 0 layer0.specular.diffuseintensity
// @param 41 0 layer0.normalmap.intensity
// @param 89 0 layer0.anisotropic.anisotropyscale
// @param 90 0 layer0.anisotropic.rotation
// @oracle set=151A2938342E811A element=1 model=static live=1
// b85289956e69's disc (spb_disc_sh_lightmap, every map at UV) with the anisotropic lobe: SAnisotropicParams @352,
// k 4 = its map (ps_151A2938342E811A_e001_efcdbd038268.ll).
#include "body_disc_sh_lightmap.hlsli"
float4 sp_efcdbd038268(VSOut i, MaterialPass p) {
    const float slice = float(i.arraytexidx);
    const float valid = uint(slice) != 0xFFFFFFFFu ? 1.0f : 0.0f;
    const SpbDslSurface surface = spb_dsl_layer(p, valid, bp_tex_array(p, 0u, i.uv, slice).rgb,
                                                bp_tex_array(p, 1u, i.uv, slice) * valid, 48u, 128u, 1.0f);
    const float2 occlusion = bp_tex_array(p, 3u, i.uv, slice).gb * valid;
    return float4(spb_dsl_lit(i, p, surface, spb_dsl_normal(i, p, i.uv), float3(0.0f, 0.0f, 0.0f), RT_LIGHTS_STATIC,
                              occlusion, bpl_aniso_k4(i, p, valid, slice, 352u)), 1.0f);
}
