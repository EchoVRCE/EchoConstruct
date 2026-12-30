// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// The engine inputs of the irradiance-volume programs (sp_ed2bce7138c6), as accessors the oracle harness serves
// under BP_ORACLE (recon/scene_backdrop/oracle/oracle_model_volume.py).

#ifndef BP_ORACLE
// irradiancecb.k_irradiance_transform for a dynamic draw: the rows of the volume the engine picks for its
// placement (volume_scene.cpp). A placement without one samples the engine's default irradiance set, whose texels
// decode to 0, so its transform is never seen.
float4x4 spv_volume_transform(VSOut i) {
    if (i.volume >= volume_count) return (float4x4)0;
    const uint row = i.volume * VOLUME_ROWS;
    return float4x4(volume_rows[row], volume_rows[row + 1u], volume_rows[row + 2u], volume_rows[row + 3u]);
}
// gTex3DTable[k_irradiance_k_idx] through k_linear_clamp_sampler, LOD 0.
float4 spv_volume_tex(VSOut i, uint k, float3 uvw) {
    if (i.volume >= volume_count) return float4(0.0f, 0.0f, 0.0f, 0.0f);
    return volume_textures[NonUniformResourceIndex(i.volume * 4u + k)].SampleLevel(lightmap_sampler, uvw, 0);
}
float spv_ggx_irradiance_intensity() { return ggx_irradiance_intensity; }
float3 spv_world_ambient_irradiance() { return world_ambient_irradiance; }
float spv_time() { return shader_time; }
float3 spv_eye_forward() { return eye_forward; }
// gTex2DFloatTable[k_non_msaa_depth_idx] at the pixel: the prepass's device depth (opaque and alpha-tested only),
// copied once per frame before the forward pass as the engine's "Fill Non-MSAA Depth" copies it.
float spv_scene_depth(uint2 px) { return scene_depth.Load(int3(px, 0)); }
// perviewcb k_projection_a / k_projection_b (@1496 / @1500): view depth = b / (device depth - a).
float2 spv_depth_linear_ab() { return depth_linear_ab; }
// The SSAO prepass's (diffuse, specular) occlusion at the pixel when k_enable_prepass is set. The preview has no
// prepass: both read 1, as with k_enable_prepass = 0.
float2 spv_ssao(VSOut i) { return float2(1.0f, 1.0f); }
// reflectioncb.k_light_mask: LPIDX's high half. A dynamic CModel's cb5 is the constant {0, 1, 0, ~0} its scene
// constructor writes, which the VS gives every dynamic draw as DYNAMIC_LPIDX.
uint spv_light_mask(VSOut i) { return i.lpidx >> 16; }
// The clustered decals (decal_scene.cpp, viewport 0): perframecb k_max_decals_per_cluster (@4344),
// k_decal_elem_masks_offset (@4348), k_num_x_clusters / k_num_xy_clusters (@812 / @816), k_cluster_range_min / max
// (@4352 / @4356), perviewcb k_viewport_idx (@76). decal_max_per_cluster is 0 on a frame with no decal record.
uint spv_decal_max_per_cluster() { return decal_max_per_cluster; }
uint spv_decal_elem_masks_offset() { return decal_elem_masks_offset; }
uint2 spv_decal_cluster_dims() { return uint2(decal_cluster_x, decal_cluster_xy); }
float2 spv_decal_cluster_range() { return decal_range; }
uint spv_viewport() { return 0u; }
uint spv_decal_cluster_word(uint index) { return decal_data.Load(DECAL_CLUSTERS_OFFSET + index * 4u); }
uint spv_decal_word(uint decal, uint byte_offset) { return decal_data.Load(decal * 128u + byte_offset); }
// gTex2DTable[index], NonUniform: the bindless index is a material_maps slot.
float4 spv_decal_tex(uint idx, float2 uv, float2 duv_dx, float2 duv_dy) {
    return material_maps[NonUniformResourceIndex(idx)].SampleGrad(base_sampler, uv, duv_dx, duv_dy);
}
// irradiancecb.k_irradiance_volume_idx (+72), which the volume-lit PSs take as their directional light: -1 =
// perframe k_primary_dir_light, else level table entry idx. Its writer (fed by the query's record: +72
// primarylighttype, +76 dirlightidx) is not traced; the preview lights every volume-lit draw with the primary, as
// the generic path does (RT_DIR_SLOT_ANY) [I].
uint spv_dir_light_idx(VSOut i) { return 0xFFFFFFFFu; }
// perframecb k_irrvol_dlshadow_bake_flags (@4336): a set bit = that light is baked into dirshadow, so it draws no
// cascades. Its writer is not traced; every bit reads clear, as the generic path assumes (BK14) [I].
uint2 spv_dlshadow_baked_mask() { return uint2(0u, 0u); }
#endif

// One channel of the volume's diffuse: t0 the DC, v = t0 (2 (t3, t1, t2) - 1). ed2bce7138c6.ll:1129-1239
float spv_volume_lobe(float t0, float3 v, float3 n) {
    if (!(t0 > 0.0f)) return 0.0f;
    const float len = sqrt(dot(v, v));
    const float ndl = (dot(v / len, n) + 1.0f) * 0.5f;
    const float r = len / t0;
    const float q = (1.0f - r) / (1.0f + r);
    return t0 * ((1.0f - q) * (r * 2.0f + 2.0f) * exp2(log2(abs(ndl)) * (r * 2.0f + 1.0f)) + q) * 0.318309873f;
}
