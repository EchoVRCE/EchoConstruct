// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=08dbca9a9519 fn=sp_08dbca9a9519
// @slots 18,19,20
// @param 12 0 layer0.basecolor.tint
// @param 13 1 layer0.basecolor.tint
// @param 14 2 layer0.basecolor.tint
// @param 15 0 layer0.basecolor.intensity
// @param 32 0 layer0.specular.metallicoffset
// @param 33 0 layer0.specular.sqrtroughness
// @param 34 0 layer0.specular.basecolortintoffset
// @param 35 0 layer0.specular.diffuseintensity
// @param 41 0 layer0.normalmap.intensity
// @param 122 0 opacityscale
// @oracle set=15452003B5EDFAB6 element=17 model=static live=1
// b85289956e69's disc as a translucent (ps_15452003B5EDFAB6_e017_08dbca9a9519.ll): the basecolor x COLOR.rgb (:866-868),
// the lights under gate 0x10 (:1852, :2217, :2687), no height_occlusion map, no decal clusters, alpha = valid x LODFADE x opacityscale x the
// basecolor map's alpha (:3495-3497). LODFADE is 1 in the preview.
#include "body_disc_sh_lightmap.hlsli"
float4 sp_08dbca9a9519(VSOut i, MaterialPass p) {
    const float slice = float(i.arraytexidx);
    const float valid = uint(slice) != 0xFFFFFFFFu ? 1.0f : 0.0f;
    const float alpha = valid * bp_matparam(p, 488u) * bp_tex_array(p, 0u, i.uv, slice).a;
    return float4(spb_disc_sh_lightmap_rgb(i, p, i.uv, float3(0.0f, 0.0f, 0.0f), i.vtxcol, RT_LIGHTS_VOLUME,
                                            float2(1.0f, 1.0f)), alpha);
}
