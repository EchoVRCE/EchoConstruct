// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=f66aa903620e fn=sp_f66aa903620e
// @slots 21,22,23,25
// @param 12 0 layer0.basecolor.tint
// @param 13 1 layer0.basecolor.tint
// @param 14 2 layer0.basecolor.tint
// @param 15 0 layer0.basecolor.intensity
// @param 32 0 layer0.specular.metallicoffset
// @param 33 0 layer0.specular.sqrtroughness
// @param 34 0 layer0.specular.basecolortintoffset
// @param 35 0 layer0.specular.diffuseintensity
// @param 41 0 layer0.normalmap.intensity
// @oracle set=308A3D01FC709078 element=5 model=dynlit3 live=1
// e17bf3322ab1's body for a dynamic model (ps_308A3D01FC709078_e005_f66aa903620e.ll): no ARRAYTEXIDX or LPIDX
// input, so every map is read at array slice 0 with no valid factor (:734-764), and the probe and light mask come
// from reflectioncb, which DYNAMIC_LPIDX carries. As in e17bf3322ab1: 4fa1655955e1's disc body with every
// material map a Texture2DArray and no emissive map; k 0 = basecolor, 1 = specular, 2 = the normal map (gTex2DArrayFloat2Table),
// 3 = height_occlusion (.g the cavity, .b the specular occlusion).
float4 sp_f66aa903620e(VSOut i, MaterialPass p) {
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
    const float2 occlusion = bp_tex_array(p, 3u, i.uv, slice).gb * valid;
    d.cavity = occlusion.x;
    d.spec_occ = occlusion.y;
    d.ssao = float2(1.0f, 1.0f);
    d.emissive = float3(0.0f, 0.0f, 0.0f);
    return float4(spd3_disc_radiance(i, d), 1.0f);
}
