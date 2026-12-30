// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=929870fb3ccb fn=sp_929870fb3ccb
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
// @param 89 0 layer0.opacity.scale
// @param 150 0 opacityscale
// @oracle set=15452003B5EDFAB6 element=6 model=static live=1
// 08dbca9a9519's translucent disc with a height_occlusion map and an opacity map (ps_15452003B5EDFAB6_e006_929870fb3ccb.ll):
// no COLOR, the lights under gate 0x10, cavity / specular occlusion = height_occlusion.gb x valid (:981-985), and
// alpha = valid x LODFADE x opacity.scale x opacityscale x the opacity map's r (:986-987, :3578-3581). LODFADE is 1 in the preview.
#include "body_disc_sh_lightmap.hlsli"
float4 sp_929870fb3ccb(VSOut i, MaterialPass p) {
    const float slice = float(i.arraytexidx);
    const float valid = uint(slice) != 0xFFFFFFFFu ? 1.0f : 0.0f;
    const float2 occlusion = valid * bp_tex_array(p, 3u, i.uv, slice).gb;
    const float alpha = valid * bp_matparam(p, 356u) * bp_matparam(p, 600u) * bp_tex_array(p, 4u, i.uv, slice).r;
    return float4(spb_disc_sh_lightmap_rgb(i, p, i.uv, float3(0.0f, 0.0f, 0.0f), 1.0f, RT_LIGHTS_VOLUME, occlusion),
                  alpha);
}
