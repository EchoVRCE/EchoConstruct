// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=9cdea8d99193 fn=sp_9cdea8d99193
// @slots 21,22,23
// @param 12 0 layer0.basecolor.tint
// @param 13 1 layer0.basecolor.tint
// @param 14 2 layer0.basecolor.tint
// @param 15 0 layer0.basecolor.intensity
// @param 32 0 layer0.specular.metallicoffset
// @param 33 0 layer0.specular.sqrtroughness
// @param 34 0 layer0.specular.basecolortintoffset
// @param 35 0 layer0.specular.diffuseintensity
// @param 41 0 layer0.normalmap.intensity
// @oracle set=0B6F98E6B0535254 element=1 model=dynlit3 live=1
// 3beae9cc50be's body (ps_0B6F98E6B0535254_e001_9cdea8d99193.ll) without the height-occlusion map: cavity and the
// specular occlusion are 1. As in 3beae9cc50be: f66aa903620e's body with the SSAO prepass pair, which
// spd3_disc_radiance applies as fc16a680064a's does. As in f66aa903620e:
// e17bf3322ab1's body for a dynamic model: no ARRAYTEXIDX or LPIDX
// input, so every map is read at array slice 0 with no valid factor (:734-764), and the probe and light mask come
// from reflectioncb, which DYNAMIC_LPIDX carries. As in e17bf3322ab1: 4fa1655955e1's disc body with every
// material map a Texture2DArray and no emissive map; k 0 = basecolor, 1 = specular, 2 = the normal map (gTex2DArrayFloat2Table),
// and no height_occlusion map.
float4 sp_9cdea8d99193(VSOut i, MaterialPass p) {
    const float slice = 0.0f;
    const float valid = 1.0f;
    const float4 base_tint = float4(bp_matparam(p, 48u), bp_matparam(p, 52u), bp_matparam(p, 56u), bp_matparam(p, 60u));
    const float4 spec = bp_tex_array(p, 1u, i.uv, slice) * valid;
    Spd3DiscSurface d;
    d.albedo = base_tint.xyz * valid * base_tint.w * bp_tex_array(p, 0u, i.uv, slice).rgb;
    d.metal = saturate(spec.r + bp_matparam(p, 128u));
    d.rough = max(spec.g * bp_matparam(p, 132u), 0.00100000005f);
    d.tint_mix = saturate(spec.b + bp_matparam(p, 136u));
    d.diffuse_scale = saturate(spec.a * bp_matparam(p, 140u));
    d.n = spd3_disc_mapped_normal(i, bp_tex_array(p, 2u, i.uv, slice).rg * valid, bp_matparam(p, 164u));
    const float2 occlusion = float2(1.0f, 1.0f);
    d.cavity = occlusion.x;
    d.spec_occ = occlusion.y;
    d.ssao = spv_ssao(i);
    d.emissive = float3(0.0f, 0.0f, 0.0f);
    return float4(spd3_disc_radiance(i, d), 1.0f);
}
