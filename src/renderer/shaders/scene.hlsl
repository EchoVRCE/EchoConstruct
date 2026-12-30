// NOTICE: parts of this file are adapted from, or describe, Echo VR's shaders, solely for interoperability (an
// accurate material preview). They are not original EchoConstruct work and this file is excluded from
// EchoConstruct's MIT licence. All rights belong to their respective owners (Echo VR's developer and publisher); no
// ownership is claimed, EchoConstruct is not affiliated with or endorsed by them, and the adapted parts will be
// removed on a rights holder's request. See NOTICE and LICENSE.
// The depth-prepass, forward-opaque and translucent-overlay shaders.
//
// ★ BAKED GI, AND NO INVENTED LIGHT. A surface whose placement resolves a lightmap row is lit by
//   the game's own diffuse-GI combine (gi_irradiance below, transcribed from ps_09.ll). A surface
//   without one falls back to N.V against the CAMERA -- geometry and viewer only, no authored
//   magnitude -- because a chosen light would be a fabricated shading constant (`05` §5).
//   No exposure and no tone curve here: the output is linear HDR radiance for the resolve.
//
// ★★ THE BASE COLOUR MAP IS SAMPLED HERE AND NOTHING CONVERTS IT. The SRV is created with the
//    texture's own DXGI format, and a base-colour map is an `_SRGB` format on 350 of the 351 the
//    static world binds — so the SAMPLER decodes sRGB to linear, this shader multiplies a LINEAR
//    albedo by the geometric shade, the HDR target is linear, and the display-resolve target view
//    does the sRGB encode in hardware. There is no `pow` anywhere in that chain and there must not
//    be one: adding a conversion here would be converting twice.
//
// ★★ A MISSING TEXTURE IS DRAWN AS A LOUD FLAG, NEVER AS WHITE. A base colour that was NAMED by a
//    material and could not be loaded renders as an unshaded magenta/black checker. Substituting
//    white would make a missing texture look like an unlit surface, which is precisely the failure
//    this preview exists to make impossible to miss.
//
// Compiled to DXIL 6.0 with -Zpr, so `float4x4` is packed row-major and matches echo::render::Mat4
// byte for byte. There is no transpose anywhere between the camera code and the GPU.

struct Instance {
    float4 world0;    // row 0 of a 3x4 affine; .w is the translation
    float4 world1;
    float4 world2;
    uint4  packed;    // x = 0xAABBGGRR, y = flags, z = class index, w = placement index (lm_placements)
    float4 colour;    // the placement's instance colour
};

#define INSTANCE_SELECTED 2u
#define INSTANCE_LAYER 64u   // render::kInstanceLayer: a read-only family layer
#define INSTANCE_PROBE_LIT 256u   // render::kProbeLitRow: no finished lighting covers it
#define INSTANCE_PREVIEW_CULLED 512u   // render::kInstancePreviewCulled
#define INSTANCE_BALL 1024u   // render::kInstanceBall
#define INSTANCE_USER_HIDDEN 2048u   // render::kInstanceUserHidden: the user's Hide, clipped in both views

cbuffer Frame : register(b0) {
    float4x4 view_proj;
    float3   camera_pos;
    float    frame_pad;
    float4   tone_block[7];         // resolve.hlsl's look fields; unread here
    float3   world_ambient;         // k_world_ambient = ambient tint x intensity
    uint     gi_enabled;
    uint     lm_placement_count;
    uint     lm_pool_vertices;
    uint     lm_slices_per_set;
    uint     volume_count;              // 0: no volume term
    float3   world_ambient_irradiance;  // k_world_ambient_irradiance (perframecb @48)
    float    ggx_irradiance_intensity;  // k_ggx_irradiance_intensity (perframecb @864)
    uint     volume_placement_count;
    uint     rt_primary_count;      // runtime_direct_term.hlsli: lights[0, this) is the primary directional
    uint     rt_light_count;
    float    fog_density;           // k_fog_density
    uint     rt_occlusion_bound;    // bit 0 DirOcc, bit 1 PunOcc, bit 2 AO0 and AO1
    uint     csm_count;             // k_cascade_num_cascades; 0: the primary light's cascades are off
    uint     rt_primary_slot;       // k_primary_dir_light_idx (runtime_direct_term.hlsli)
    uint     rt_level_slots;        // the level's directional-light table, at runtime_lights[rt_light_count]
    float3   eye_forward;           // k_eye_zaxis: the camera's forward, for the cascade depth fade
    uint     game_view;             // bit 0: Game View (no selection tint, no placeholder); bit 1: placeholder probe; bit 2: program emissive off
    float4   csm_rows[3];           // k_cascade_mats[0]: world -> cascade-0 uvz, row r . (p, 1)
    float4   csm_splits;            // k_cascade_splits: view depth where each cascade ends
    float4   csm_offsets[4];        // k_cascade_offsets: cascade-0 uvz -> cascade c: (p0 + off) * scale
    float4   csm_scales[4];         // k_cascade_scales: xyz scale, w the box margin factor K
    float3   world_ambient_spec;    // k_world_ambient_spec (perframecb @32)
    uint     probe_count;           // 0: no ambient specular
    float2   sgopts;                // k_sgopts.xy: sg_rough_cutoff, cubemap_offset
    uint     probe_placement_count;
    float    shader_time;           // k_time0_x, seconds
    float    k_exposure;            // perframecb k_exposure: the backdrop programs divide by exp2 of it
    uint     gi_page;               // the lightmap page gi_lightmap holds (CGMeshData+132's index space)
    uint     env_light_words;       // env_light's length; 0: none bound
    float    sg_sharpness;          // k_sgopts.z (perframecb @856)
    float    sg_ambient_spec;       // k_sgopts.w (perframecb @860)
    uint     decal_max_per_cluster; // k_max_decals_per_cluster (perframecb @4344); 0: no decal is bound
    uint     decal_elem_masks_offset;   // k_decal_elem_masks_offset (@4348)
    uint     decal_cluster_x;       // k_num_x_clusters (@812)
    uint     decal_cluster_xy;      // k_num_xy_clusters (@816)
    float2   decal_range;           // k_cluster_range_min / max (@4352 / @4356)
    uint     radiance_frame;        // 1: GI or the volume term is live, so lit draws write radiance
    float2   depth_linear_ab;       // k_projection_a / b for this projection: view depth = b / (scene_depth - a)
    uint     material_array_base;   // descriptors from material texture i's Texture2D view to its Texture2DArray view
    float    frame_pad2;
    float4   fog_rows[4];           // perframecb rows 11-14: k_fog_color, k_fog_depth, k_fog_low_color, k_fog_hi_color
    uint     ball_probe;            // the material ball's probe, volume and LPIDX: what a mover at its position takes
    uint     ball_volume;
    uint     ball_lpidx;
    uint     ball_pad;
};

// One root constant, set per batch. The values are render::ShadeMode and are the wire format
// between material_scene.hpp and this file.
#define SHADE_FLAT     0u
#define SHADE_TEXTURED 1u
#define SHADE_MISSING  2u
#define SHADE_SELECTION 3u
#define SHADE_STALE_HATCH 4u
#define SHADE_HIDDEN_IN_GAME 5u

#include "material_law.hlsli"

#define BATCH_EMISSIVE_BOUND 1u   // an emissive map sits at t6
#define BATCH_TRANSLUCENT    2u   // a blended pipeline state: alpha is coverage, radiance is never encoded
#define BATCH_ALPHA_TEST     4u   // clip where the base colour's alpha is below alpha_cutoff
#define BATCH_FRESNEL        8u   // layer0.transmittance.enablefresnel
#define BATCH_NO_MATERIAL    16u  // the batch's material did not resolve
#define BATCH_ENV_LIT        32u  // a backdrop row: mesh_row holds its env_light record's offset
#define BATCH_DYNAMIC        64u  // a dynamic model (CModelCR): its LPIDX is DYNAMIC_LPIDX, GI or not
#define BATCH_CANVAS_EMISSIVE 128u // the emissive map at t6 is a canvas RT a receiver's override swapped in
#define DYNAMIC_LPIDX        0x10000u   // lightmap_scene.hpp kDynamicLpidx: light mask 1, probe 0, dl 0
#define DYNAMIC_DIRLIGHT_MASK 0xFFFFFFFFu   // lightmap_scene.hpp kDynamicDirlightMask: every directional light
#define GAME_VIEW            1u
#define GAME_VIEW_PLACEHOLDER_PROBE 2u
#define GAME_VIEW_EMISSIVE_OFF 4u   // shader programs draw with every emissive term zeroed (a test mutant)
#define GAME_VIEW_THUMB_FULLBRIGHT 8u   // preview.hpp ThumbnailLighting::Fullbright
#define GAME_VIEW_THUMB_TOP_SUN 16u     // ThumbnailLighting::TopSun
#define GAME_VIEW_DIM_UNSELECTED 32u    // face mode: every instance but the selected target draws dimmed
#define GAME_VIEW_DIM_LAYERS 64u        // preview.hpp set_dim_layers: View > Dim inactive layers
#define GAME_VIEW_PREVIEW_GHOST 128u    // preview.hpp set_vis_preview Ghost: culled instances dimmed and tinted
#define GAME_VIEW_PREVIEW_HIDE 256u     // set_vis_preview Hide: culled instances not drawn
#define GAME_VIEW_DEBUG_UNLIT 512u      // preview.hpp DebugView Unlit and Wireframe: the surface's own colour
#define GAME_VIEW_DEBUG_NORMALS 1024u   // DebugView Normals: the world normal as a colour
#define GAME_VIEW_DEBUG_OVERDRAW 2048u  // DebugView Overdraw: one step per layer, on an additive pipeline state
#define GAME_VIEW_WORK_LIGHT 4096u      // ThumbnailLighting::WorkLight, set together with GAME_VIEW_THUMB_TOP_SUN
#define GAME_VIEW_SELECTION_AS_IS 16384u  // preview.hpp set_selection_look: the selection is shaded like everything else
#define GAME_VIEW_LIVE 8192u            // the map itself: no probe capture, material ball, thumbnail or work light
static const float kUnfinishedLight = 0.12f;   // before the level's tone curve
static const float kEvenLight = 0.5f;         // the same for the selection's even light
static const float3 kPlaceholderProbe = float3(0.0f, 1.0f, 1.0f);   // preview.hpp kPlaceholderProbeRgb

cbuffer Batch : register(b1) {
    uint shade_mode;
    uint mesh_row;      // the batch's row in its model's mesh table; ~0u for markers and dynamics
    uint batch_bits;
    float alpha_cutoff;
    MaterialLawParams law;
    float3 transmittance;   // layer0.transmittance scale x tint: the dual-source factor, map read as 1
    float  fresnel_factor;
    float  opacity;         // opacityscale, whether or not the law is on
    float  sqrt_roughness;  // layer0.specular.sqrtroughness; < 0: no specular layer
    float  metallic;        // layer0.specular.metallicoffset
    uint   pass_index;      // the batch's row in material_passes; PASS_NONE: none
};

// Per batch, the maps and constants beyond the root constants' room (preview_d3d12.cpp MaterialPassGpu).
// A map is an index into material_maps, PASS_NONE when not bound.
#define PASS_NONE          0xFFFFFFFFu
#define PASS_RIM0_INVERT   1u
#define PASS_RIM1_INVERT   2u
#define PASS_HEIGHT_INVERT 4u
#define PASS_SPECULAR_LAW  8u
#define PASS_HEIGHT_INVERT2 16u
#define PASS_GLOW_ONLY     32u
#define PASS_BACKDROP      64u
#define PASS_FX            128u
#define PASS_LIT_BACKDROP  256u
#define PASS_PROGRAM       512u
#define PASS_SHADER_PROGRAM 1024u
#define PASS_UNIT_TARGET1  2048u   // a shader program's stock PS stores SV_Target1 = (1, 1, 1, 1)
#define PASS_COMPUTED_TARGET1 4096u   // a shader program's stock PS computes SV_Target1: bp_target1
#define PASS_STOCK_TRANSMITTANCE 8192u   // stock_transmittance.hpp: prog_maps 0 / 1, matparam dwords 0 / 1
#define PASS_NO_LIVE_LIGHTS 16384u   // the stock PS binds no k_clustered_lights: no point or spot light reaches it
#define PASS_NO_BAKED_GI   32768u   // the stock PS samples no GI array: the game's indirect light on it is 0
// The top bits: layer k + 1's LAYER_EDGE_* at shift 26 + 2k (layer_edges.hpp LayerEdge).
#define PASS_LAYER_EDGE_SHIFT 26u
#define LAYER_EDGE_CLAMP   1u
#define LAYER_EDGE_BORDER  2u
#define LAYER_EDGE_CLAMP_V 3u
#define GLOW_INVERT        1u
#define GLOW_NEAR_FADE     2u
struct GlowLayer {
    uint   bits;
    float3 radiance;
    float  falloff;
    float4 uv, uv2;   // uscale, vscale, uoffset, voffset
    float  flow_phase, flow_scale, near_start, near_end;
};
// A class -1 backdrop PS's compiled-in constants (backdrop_shaders.hpp).
struct BackdropLayer {
    float  rate, phase, frames;
    uint   pingpong;
    float2 grid, scroll;
    float  offset_u, offset_t;
    uint   weights;
    float  noise_uv, noise_scale, noise_offset;
    float3 colour;
    uint   clamp_rgb;
    float2 pad;
};
// The laser-filler PSs' material fields (fx_shaders.hpp); the scroll directions are compiled in.
struct FxLayer {
    uint   flow;
    float3 radiance;
    float  opacity, scroll_speed;
    float2 scroll;
    float4 uv, base_uv;
    float2 base_scroll;
    float  base_scroll_speed, flow_scroll_speed;
    float4 flow_uv;
    float  flow_speed, flow_offset, flow_scale, weight_scale;
    float  weight_offset, blend_fade, emissive_factor, opacity_factor;
};
struct EmissiveLayer {
    float4 uv;
    float  scroll_speed;
    float4 flow_uv;
    float  flow_scroll_speed, flow_offset;
};
struct MaterialPass {
    uint   rim0_map, normal0_map, rim1_map, mask1_map;
    uint   specular0_map, mask2_map;
    uint   glow1_map, glow1_map2, flow1_map, glow2_map, glow2_map2, flow2_map;
    uint   backdrop_atlas, backdrop_noise;
    uint   fx_emissive, fx_base;
    uint   layer1_emissive_map, layer2_emissive_map, layer3_emissive_map, flow0_map;
    uint   lit_base, lit_flow, lit_mask;   // lit_backdrop_ps's layer0_albedo_map, layer1_flowmap_map, layer1_blend_mask
    uint   prog_maps[16];                  // a backdrop program's element inputs, in its bp_tex order
    uint   bits;
    float  tint_offset, diffuse_intensity;   // layer0.specular.basecolortintoffset, .diffuseintensity
    float3 rim0_radiance;   // layerN.rimlighting tint x intensity x emissivescale
    float  rim0_falloff;
    float3 rim1_radiance;
    float  rim1_falloff;
    float  normal_intensity, weight_scale, weight_offset, blend_fade;
    float  height_scale, height_offset, emissive_blend;
    float  weight_scale2, weight_offset2, blend_fade2, height_scale2, height_offset2, emissive_blend2;
    GlowLayer glow[2];
    BackdropLayer backdrop;
    FxLayer fx;
    EmissiveLayer emissive_layers[3];
    EmissiveLayer layer0_emissive;
    uint   program;   // backdrop_programs_dispatch.hlsli's id under PASS_PROGRAM, shader_programs_dispatch.hlsli's under PASS_SHADER_PROGRAM
    uint   param_base;   // its matparamcb dwords: their byte offset in material_pass_bytes (bp_matparam)
    uint   param_count;  // how many; a dword past them reads 0
    float4 layer0_uv;    // BatchPass::layer0_uv: uscale, vscale, uoffset, voffset
    float  layer0_scroll_speed;
};
#define MATERIAL_PASS_BYTES 804u   // preview_d3d12.cpp's sizeof(MaterialPassGpu)

StructuredBuffer<Instance> instances : register(t0);
Texture2D<float4>          base_colour_map : register(t1);
SamplerState               base_sampler : register(s0);
SamplerState               base_clamp_sampler : register(s2);     // base_sampler with another edge
SamplerState               base_border_sampler : register(s3);
SamplerState               base_clamp_v_sampler : register(s4);
Texture2D<float4>          emissive_map : register(t6);
StructuredBuffer<MaterialLayerLaw> batch_layers : register(t8);   // three rows per batch, at law.layer_row * 3
// One MaterialPass row per batch (and canvas copy), then the rows' matparamcb dwords: a raw buffer, so a
// program's parameter block is as long as its matparamcb and not a fixed array in every row.
ByteAddressBuffer material_pass_bytes : register(t16);
MaterialPass material_pass(uint index) { return material_pass_bytes.Load<MaterialPass>(index * MATERIAL_PASS_BYTES); }
Texture2D<float4>          material_maps[] : register(t0, space9);
// The same descriptors as material_maps (the root table's second range at offset 0), read as arrays.
Texture2DArray<float4>     material_array_maps[] : register(t0, space10);

// Baked GI, resolved on the CPU by lightmap_scene.cpp exactly as the engine's static-instance init
// resolves it: per placement a run of per-mesh-row records, (set << 24) | first LIGHTUV vertex.
StructuredBuffer<uint3>    lm_placements : register(t2);   // first row record, row count, LPIDX
StructuredBuffer<uint>     lm_rows : register(t3);
StructuredBuffer<uint>     lm_uv_pool : register(t4);   // R16G16_UNORM, one per vertex
// A backdrop row's lighting (mesh_scene.hpp kEnvLightHeaderWords): {LPIDX, probe, set, page}, then its
// TEXCOORD4 as two float words per row vertex when it names a page.
StructuredBuffer<uint>     env_light : register(t19);
Texture2DArray<float4>     gi_lightmap : register(t5);  // k_ambient_lightmaps, BC6H_UF16
SamplerState               lightmap_sampler : register(s1);   // k_linear_clamp_sampler

// The irradiance volumes (volume_scene.cpp): per placement the volume the engine picks, the
// four k_irradiance textures of every volume, and each volume's k_irradiance_transform rows.
#define VOLUME_NONE 0xFFFFFFFFu
#define VOLUME_ENGINE_DEFAULT 0xFFFFFFFEu   // a static instance: all-black default irradiance
StructuredBuffer<uint>     volume_of_placement : register(t7);
Texture3D<float4>          volume_textures[96] : register(t0, space1);   // kMaxPreviewVolumes x 4
Texture3D<float2>          volume_shadow_atlas : register(t96, space1);  // (dirshadow, lightshadow), volume_scene.cpp
StructuredBuffer<float4>   volume_rows : register(t0, space2);
// The clustered decals (decal_scene.hpp): kDecalMaxPerCluster 128-B SGDecal records, then the cluster words.
ByteAddressBuffer          decal_data : register(t20);
#define DECAL_CLUSTERS_OFFSET 65536u

#include "runtime_direct_term.hlsli"
#include "translucent_lighting.hlsli"

Texture2DArray<float>            dir_occ_map : register(t10);      // k_dirlight_occlusion_map, BC4_UNORM
Texture2DArray<float>            pun_occ_map : register(t11);      // k_punctual_occlusion_map
Texture2DArray<float4>           ao0_map : register(t17);          // k_ambient_lightmap_ao0
Texture2DArray<float4>           ao1_map : register(t18);          // k_ambient_lightmap_ao1
StructuredBuffer<RuntimeLight>   runtime_lights : register(t9);
Texture2DArray<float4>           csm_moments : register(t12);      // the cascades' 4-moment maps, RGBA16_UNORM

#include "cascade_term.hlsli"
#include "ambient_spec_term.hlsli"

// The level's reflection probes (probe_scene.hpp). The stock cubes today; a baked probe set binds here too.
TextureCubeArray<float4>          probe_cubes : register(t13);
StructuredBuffer<ProbeBoxRecord>  probe_boxes : register(t14);
StructuredBuffer<uint>            placement_probe : register(t15);
Texture2D<float>                  scene_depth : register(t21);       // k_non_msaa_depth: the prepass depth, copied

struct VSIn {
    float3 pos    : POSITION;
    float3 normal : NORMAL;
    float2 uv     : TEXCOORD0;
    float4 vtxcol : COLOR0;
    float4 tangent : TANGENT;
    float4 vtxcol1 : COLOR1;
    float2 uv1    : TEXCOORD1;
    uint   vid    : SV_VertexID;   // row-local: D3D does not add BaseVertexLocation
};

struct VSOut {
    float4               clip   : SV_Position;
    float3               world  : WORLDPOS;
    float3               normal : NORMAL;
    float4               col    : COLOR0;
    float3               vtxcol : COLOR1;   // the VS's COLOR output; `col` is the instance's display colour
    float2               uv     : TEXCOORD0;
    float2               uv1    : TEXCOORD1;  // the stock UV1.zw
    float4               tangent : TANGENT;   // world, normalized per vertex as the game's VS does; w the sign
    float3               blend  : BLEND;      // COLOR1.xyz: the layer weights; layer1's rim reads x
    float                vtxalpha : VTXALPHA; // the VS's COLOR.w: the vertex colour's alpha, unconverted
    float2               lightuv : LIGHTUV;
    nointerpolation int  lightset : LIGHTSET;   // LIGHTUV.z; -1 = no baked lighting
    nointerpolation uint flags  : FLAGS;
    nointerpolation uint volume : VOLUME;   // VOLUME_NONE = no volume term
    nointerpolation uint lpidx  : LPIDX;    // SGInstanceDataPacked +28 (runtime_direct_term.hlsli)
    nointerpolation uint dlmask : DLMASK;   // reflectioncb.k_dirlight_mask: a dynamic's ~0, else LPIDX's dl byte
    nointerpolation uint probe  : PROBE;    // the placement's reflection probe; >= probe_count: none
    nointerpolation uint lightk : LIGHTK;   // GI slices per set of the page `lightset` reads: 1, 4 or 5
    nointerpolation uint arraytexidx : ARRAYTEXIDX;   // the stock LPIDX register's .y: the material array maps' slice
};

float4 unpack_rgba(uint v) {
    return float4(v & 0xFFu, (v >> 8) & 0xFFu, (v >> 16) & 0xFFu, (v >> 24) & 0xFFu) / 255.0f;
}

VSOut vs_instanced(VSIn v, uint iid : SV_InstanceID) {
    Instance inst = instances[iid];

    float3 world = float3(dot(inst.world0.xyz, v.pos) + inst.world0.w,
                          dot(inst.world1.xyz, v.pos) + inst.world1.w,
                          dot(inst.world2.xyz, v.pos) + inst.world2.w);

    // The marker transform is rotation x per-axis scale, and an actor's authored scale may be
    // non-uniform, so the normal needs the inverse transpose rather than the matrix itself. For
    // this shape the columns are R_i * s_i, hence dot(c_i, c_i) == s_i^2 and the division below IS
    // the inverse transpose. The epsilon guards a zero-scale actor, which would otherwise produce
    // a NaN normal and a black hole in the frame; it is numerical, not a look.
    float3 c0 = float3(inst.world0.x, inst.world1.x, inst.world2.x);
    float3 c1 = float3(inst.world0.y, inst.world1.y, inst.world2.y);
    float3 c2 = float3(inst.world0.z, inst.world1.z, inst.world2.z);
    float3 normal = c0 * (v.normal.x / max(dot(c0, c0), 1e-12f))
                  + c1 * (v.normal.y / max(dot(c1, c1), 1e-12f))
                  + c2 * (v.normal.z / max(dot(c2, c2), 1e-12f));

    VSOut o;
    o.clip = mul(view_proj, float4(world, 1.0f));
    o.world = world;
    o.normal = normal;
    o.col = unpack_rgba(inst.packed.x);
    o.uv = v.uv;
    o.uv1 = v.uv1;
    const float3 tangent = c0 * v.tangent.x + c1 * v.tangent.y + c2 * v.tangent.z;
    o.tangent = float4(dot(tangent, tangent) > 0.0f ? normalize(tangent) : tangent, v.tangent.w);
    o.blend = v.vtxcol1.xyz;
    o.vtxcol = law_vertex_colour(v.vtxcol.rgb, inst.colour);
    o.vtxalpha = v.vtxcol.a;
    o.flags = (game_view & (GAME_VIEW | GAME_VIEW_SELECTION_AS_IS)) != 0u ? inst.packed.y & ~INSTANCE_SELECTED : inst.packed.y;
    // Behind the near plane: every vertex of a culled instance is clipped, so it writes neither colour nor depth.
    if ((inst.packed.y & INSTANCE_PREVIEW_CULLED) != 0u && (game_view & GAME_VIEW_PREVIEW_HIDE) != 0u) o.clip = float4(0.0f, 0.0f, -1.0f, 1.0f);
    if ((inst.packed.y & INSTANCE_USER_HIDDEN) != 0u) o.clip = float4(0.0f, 0.0f, -1.0f, 1.0f);
    o.lightuv = float2(0.0f, 0.0f);
    o.lightset = -1;
    o.lightk = lm_slices_per_set;
    o.lpidx = 0u;
    // SGInstanceDataPacked +44 is runtime state no decoded resource holds; the one capture of it read 0 on all 732
    // world-geometry records (E4d). Every material-bound texture has ArraySize 1, so any slice but ~0 reads slice 0.
    o.arraytexidx = 0u;
    o.volume =inst.packed.w < volume_placement_count ? volume_of_placement[inst.packed.w] : VOLUME_NONE;
    // The preview's GI can be off for its own reasons (a refused page); statics then keep the stand-in.
    if (gi_enabled == 0u && o.volume == VOLUME_ENGINE_DEFAULT) o.volume = VOLUME_NONE;
    o.probe = inst.packed.w < probe_placement_count ? placement_probe[inst.packed.w] : 0xFFFFFFFFu;
    if (gi_enabled != 0u && inst.packed.w < lm_placement_count) {
        const uint3 run = lm_placements[inst.packed.w];
        o.lpidx = run.z;
        if (mesh_row < run.y) {
            const uint record = lm_rows[run.x + mesh_row];
            const uint first = record & 0x007FFFFFu;
            if (record != 0xFFFFFFFFu && first + v.vid < lm_pool_vertices) {
                const uint packed_uv = lm_uv_pool[first + v.vid];
                o.lightuv = float2(packed_uv & 0xFFFFu, packed_uv >> 16) / 65535.0f;
                o.lightset = int(record >> 24);
                // one-slice pages never share a scene with directional ones (load_gi_pages)
                o.lightk = (record & 0x00800000u) != 0u ? 5u : lm_slices_per_set == 1u ? 1u : 4u;
            }
        }
    }
    if ((batch_bits & BATCH_DYNAMIC) != 0u) o.lpidx = DYNAMIC_LPIDX;
    if ((inst.packed.y & INSTANCE_BALL) != 0u) {
        o.lightuv = float2(0.0f, 0.0f);
        o.lightset = -1;
        o.lpidx = ball_lpidx;
        o.probe = ball_probe;
        o.volume = ball_volume;
    }
    // A scene mesh-list row: LIGHTUV.xy is its own TEXCOORD4 and LIGHTUV.z reflectioncb.k_lightmap_index;
    // a row naming a page other than the one gi_lightmap holds samples the engine's black default.
    if ((batch_bits & BATCH_ENV_LIT) != 0u && mesh_row + 4u <= env_light_words) {
        o.lpidx = env_light[mesh_row];
        o.probe = env_light[mesh_row + 1u];
        const uint set = env_light[mesh_row + 2u];
        const uint uv = mesh_row + 4u + 2u * v.vid;
        if (gi_enabled != 0u && env_light[mesh_row + 3u] == gi_page && set <= 0xFFu && uv + 1u < env_light_words) {
            o.lightuv = asfloat(uint2(env_light[uv], env_light[uv + 1u]));
            o.lightset = int(set);
        }
    }
    o.dlmask = (batch_bits & BATCH_DYNAMIC) != 0u ? DYNAMIC_DIRLIGHT_MASK : (o.lpidx >> 8) & 0xFFu;
    return o;
}

#include "gi_term.hlsli"
#include "volume_term.hlsli"
#include "stale_hatch.hlsli"

// On a level whose baked GI is live, what this pass cannot light the game's way -- the missing-
// texture flag, the selection highlight, a marker, a dynamic placement without a volume -- is an editor
// stand-in with a display colour, not radiance. It reaches the resolve as -(1 + colour), which the
// resolve passes through untouched, so the level's exposure neither blows it out nor moves the
// flag off the exact colour its oracle counts. Opaque only: a blended write would mix the encoding
// with the radiance under it. A frame with no lighting input live keeps its unlit frame as it was.
float4 display_referred(float3 colour, float alpha) {
    const bool encode = radiance_frame != 0u && alpha >= 1.0f && (batch_bits & BATCH_TRANSLUCENT) == 0u;
    return encode ? float4(-1.0f - colour, alpha) : float4(colour, alpha);
}

// The runtime lights' sum at a surface: gate 8 with DirOcc/PunOcc for a lightmapped one [ps_09.ll:4929-4997],
// the same gate with dirshadow/lightshadow for a moving volume-lit one [7014357709ad5097 :1081-1083, :2162-2170 for the
// shadows; its own 0x10 gate belongs to the LODFADE family].
// What the specular layer makes of the base colour [ps 52b2efc7.ll:1240-1252, 2357-2385]. Without the
// law (no specular layer, or the knob off) the diffuse is the base colour and F0 lerp(0.03, base, metallicoffset).
// Layer 0's maps sample through the material's layer0.uvtransform (material_law.hpp MaterialLayerUv).
float2 layer0_map_uv(VSOut i) {
    if (pass_index == PASS_NONE) return i.uv;
    const MaterialPass p = material_pass(pass_index);
    return i.uv * p.layer0_uv.xy + p.layer0_uv.zw + float2(0.0f, p.layer0_scroll_speed * shader_time);
}

struct LitSurface {
    float3 diff_colour;
    float3 f0;
    float  sqrt_roughness;   // < 0: no specular layer
    float  alpha;            // the lights' GGX alpha, sqrt_roughness^2
    bool   shades_specular;  // the specular map law ran: the lights' GGX lobe applies
};

LitSurface lit_surface(VSOut i, float3 base) {
    LitSurface s;
    s.diff_colour = base;
    s.f0 = lerp(float3(0.03f, 0.03f, 0.03f), base, metallic);
    s.sqrt_roughness = sqrt_roughness < 0.0f ? -1.0f : max(sqrt_roughness, 0.001f);
    s.alpha = 1.0f;
    s.shades_specular = false;
    if (pass_index == PASS_NONE) return s;
    const MaterialPass p = material_pass(pass_index);
    if ((p.bits & PASS_SPECULAR_LAW) == 0u) return s;
    const float4 t = p.specular0_map != PASS_NONE ? material_maps[p.specular0_map].Sample(base_sampler, layer0_map_uv(i))
                                                  : float4(0.0f, 1.0f, 0.0f, 1.0f);
    const float  m = saturate(t.r + metallic);
    const float  tint = saturate(t.b + p.tint_offset);
    s.diff_colour = base * (1.0f - m) * saturate(p.diffuse_intensity * t.a);
    // F0 is the metallic lerp, then toward an overlay of the base colour on it by the tint.
    const float3 s0 = lerp(float3(0.03f, 0.03f, 0.03f), base, m);
    const float3 upper = float3(s0 > 0.5f);
    const float3 overlay = saturate(upper * (1.0f - 2.0f * (1.0f - base) * (1.0f - s0)) + (1.0f - upper) * 2.0f * base * s0);
    s.f0 = lerp(s0, overlay, tint);
    s.sqrt_roughness = max(sqrt_roughness * t.g, 0.001f);
    s.alpha = s.sqrt_roughness * s.sqrt_roughness;
    s.shades_specular = true;
    return s;
}

float3 runtime_direct_at(VSOut i, float3 n, LitSurface surface, uint gate, uint primary_slot, float dir_occ, float pun_occ) {
    RuntimeSurface s;
    s.p = i.world;
    s.n = n;
    s.v = normalize(camera_pos - i.world);
    s.diff_colour = surface.diff_colour;
    // F0 = 0 closes rt_brdf's saturate(dot(F0, 333)) gate: without the specular map the lights shade diffuse only.
    s.f0 = surface.shades_specular ? surface.f0 : float3(0.0f, 0.0f, 0.0f);
    s.alpha = surface.alpha;
    float primary_shadow = 1.0f;
    const bool primary_reaches = (batch_bits & BATCH_DYNAMIC) != 0u ? rt_dirlight_mask_reaches(i.dlmask, primary_slot)
                                                                  : rt_primary_reaches(i.lpidx, primary_slot);
    if (rt_primary_count != 0u && primary_reaches) {
        primary_shadow = csm_count != 0u ? csm_primary_shadow(i.world, dir_occ) : rt_unshadowed_primary(runtime_lights[0], dir_occ);
    }
    // A PS without k_clustered_lights has no punctual loop; its directional lights reach it by other inputs.
    const bool punctual = pass_index == PASS_NONE || (material_pass(pass_index).bits & PASS_NO_LIVE_LIGHTS) == 0u;
    return rt_direct(runtime_lights, rt_primary_count, rt_light_count, rt_level_slots, s, gate, i.lpidx, primary_slot,
                     primary_shadow, dir_occ, pun_occ, camera_pos, fog_density, punctual);
}

// The reflection probe's share of the specular sum [ps_09.ll:2487-2497, 3162-3209], occluded by the
// lightmap's bent cone where LIGHTUV is not all zero [ps 52b2efc7.ll:2432-2492]: the reflection ray in the
// interpolated vertex (T, B, N) basis. A volume-lit surface has no lightmap and reads 1.
float3 ambient_spec_at(VSOut i, float3 n, LitSurface s) {
    if (i.probe >= probe_count || s.sqrt_roughness < 0.0f) return float3(0.0f, 0.0f, 0.0f);
    const float3 v = normalize(camera_pos - i.world);
    float occlusion = 1.0f;
    const float3 lm = float3(i.lightuv, float(i.lightset));
    if (i.lightset >= 0 && (rt_occlusion_bound & 4u) != 0u && any(lm != 0.0f)) {
        const float3 bitangent = cross(i.normal, i.tangent.xyz) * i.tangent.w;
        occlusion = ambient_spec_occlusion(ao0_map.SampleLevel(lightmap_sampler, lm, 0), ao1_map.SampleLevel(lightmap_sampler, lm, 0),
                                           reflect(-v, n), i.tangent.xyz, bitangent, i.normal);
    }
    return ambient_specular(probe_cubes, lightmap_sampler, probe_boxes[i.probe], i.probe, i.world, n, v, s.sqrt_roughness, s.f0,
                            occlusion, sgopts, world_ambient_spec);
}

// The SH share of the ambient specular on a lightmapped surface [ps_09.ll:2539, 2589-2590, 2974-2977]:
// what the probe does not take of the roughness split, times k_world_ambient_spec (zero with the knob off).
float3 sh_spec_at(VSOut i, float3 n, LitSurface s) {
    if (s.sqrt_roughness < 0.0f) return float3(0.0f, 0.0f, 0.0f);
    if (i.lightk == 5u) {
        return gi_basis5_specular(i.lightuv, i.lightset, n, i.tangent, normalize(camera_pos - i.world), s.sqrt_roughness, s.f0)
               * world_ambient_spec;
    }
    const float weight = 1.0f - ambient_spec_probe_weight(s.sqrt_roughness, sgopts);
    if (!(weight > 0.0f)) return float3(0.0f, 0.0f, 0.0f);
    return gi_sh_specular(i.lightuv, i.lightset, i.lightk, n, normalize(camera_pos - i.world), s.sqrt_roughness, s.f0)
           * (weight * world_ambient_spec);
}

// Rim lighting joins the emissive sum [ps 52b2efc7.ll:1286-1368, 4886]: layer0's on the normal-mapped
// normal, layer1's on the vertex normal times its blend weight. False when the batch draws neither.
bool rim_emissive_at(VSOut i, float3 v, inout float3 emissive) {
    if (pass_index == PASS_NONE) return false;
    const MaterialPass p = material_pass(pass_index);
    if (p.rim0_map == PASS_NONE && p.rim1_map == PASS_NONE) return false;
    const float3 n = normalize(i.normal);
    if (p.rim0_map != PASS_NONE) {
        float3 n0 = n;
        if (p.normal0_map != PASS_NONE && dot(i.tangent.xyz, i.tangent.xyz) > 0.0f) {
            n0 = layer0_mapped_normal(material_maps[p.normal0_map].Sample(base_sampler, layer0_map_uv(i)).rg, p.normal_intensity, n, i.tangent);
        }
        emissive += rim_emissive(p.rim0_radiance, p.rim0_falloff, (p.bits & PASS_RIM0_INVERT) != 0u,
                                 material_maps[p.rim0_map].Sample(base_sampler, i.uv).rgb, n0, v);
    }
    if (p.rim1_map != PASS_NONE) {
        const float w = layer1_emissive_weight(i.blend.x, material_maps[p.mask1_map].Sample(base_sampler, i.uv).r,
                                               p.weight_scale, p.weight_offset, p.blend_fade, p.height_scale,
                                               p.height_offset, (p.bits & PASS_HEIGHT_INVERT) != 0u, p.emissive_blend);
        emissive += w * rim_emissive(p.rim1_radiance, p.rim1_falloff, (p.bits & PASS_RIM1_INVERT) != 0u,
                                     material_maps[p.rim1_map].Sample(base_sampler, i.uv).rgb, n, v);
    }
    return true;
}

// layer0's share of the emissive after layers 1 and 2 blend over it: e0 x (1 - w1 x emissiveblendfactor1)
// x (1 - w2 x emissiveblendfactor2) [ps ecbfd63c.ll:1297-1305, 1342-1351, 1362-1379]; a single-layer
// material keeps 1 (its emissiveblendfactors read 0).
// A layer without a bound mask has h = 1 (that variant's weight has no height term).
float layer_emissive_weight(float blend_input, uint mask_map, float2 uv, float weight_scale, float weight_offset,
                            float fade, float height_scale, float height_offset, bool invert_height, float factor) {
    if (mask_map == PASS_NONE) return layer1_emissive_weight(blend_input, 0.0f, weight_scale, weight_offset, fade, 0.0f, 1.0f, false, factor);
    return layer1_emissive_weight(blend_input, material_maps[mask_map].Sample(base_sampler, uv).r, weight_scale,
                                  weight_offset, fade, height_scale, height_offset, invert_height, factor);
}

// One flow-displaced sample through a uvtransform: the two phases lerped by |.5 - p| x 2
// [ps d20ff0db.ll:1085-1135].
float3 flow_sample(uint map, float2 uv, float2 flow, GlowLayer g, float4 xf) {
    const float2 a = uv + flow * (g.flow_phase * g.flow_scale);
    const float2 b = uv + flow * (frac(g.flow_phase + 0.5f) * g.flow_scale);
    const float3 sa = material_maps[map].Sample(base_sampler, a * xf.xy + xf.zw).rgb;
    const float3 sb = material_maps[map].Sample(base_sampler, b * xf.xy + xf.zw).rgb;
    return lerp(sa, sb, abs(0.5f - g.flow_phase) * 2.0f);
}

float3 glow_rim(GlowLayer g, uint map, uint map2, uint flow_map, float2 uv, float x, float eye_distance) {
    if (map == PASS_NONE) return float3(0.0f, 0.0f, 0.0f);
    const float2 flow = flow_map != PASS_NONE ? material_maps[flow_map].Sample(base_sampler, uv).rg * 2.0f - 1.0f : float2(0.0f, 0.0f);
    float3 rim = g.radiance * flow_sample(map, uv, flow, g, g.uv);
    if (map2 != PASS_NONE) rim *= flow_sample(map2, uv, flow, g, g.uv2);
    if ((g.bits & GLOW_INVERT) != 0u) x = 1.0f - x;
    float fade = 1.0f;
    if ((g.bits & GLOW_NEAR_FADE) != 0u)
        fade = saturate((eye_distance - g.near_start) / (max(g.near_end, g.near_start + 0.01f) - g.near_start));
    return rim * (fade * exp2(log2(x) * g.falloff));
}

// The rim-only PS's colour [ps d20ff0db.ll:1128-1253]: layer1's rim x w1 x (1 - w2) + layer2's x w2, w as
// layer_emissive_weight with no mask. No lighting, alpha 1; the blend state does the rest.
float3 glow_emissive(VSOut i, float3 v, float d) {
    const MaterialPass p = material_pass(pass_index);
    const float x = saturate(1.0f - dot(v, normalize(i.normal)));
    const float w1 = layer_emissive_weight(i.blend.x, PASS_NONE, i.uv, p.weight_scale, p.weight_offset, p.blend_fade, 0.0f,
                                           1.0f, false, p.emissive_blend);
    const float w2 = layer_emissive_weight(i.blend.y, PASS_NONE, i.uv, p.weight_scale2, p.weight_offset2, p.blend_fade2, 0.0f,
                                           1.0f, false, p.emissive_blend2);
    return glow_rim(p.glow[0], p.glow1_map, p.glow1_map2, p.flow1_map, i.uv, x, d) * (w1 * (1.0f - w2))
           + glow_rim(p.glow[1], p.glow2_map, p.glow2_map2, p.flow2_map, i.uv, x, d) * w2;
}

// Layer k + 1's own emissive texel in the layered unlit PS [a9d6a6c0 .ll:1337, 1378-1401, 1442]: UV0,
// displaced by (2 flow.rg - 1) x offset, then the layer's uvtransform scrolling on v. Without a pass row,
// layer 0's texel as before; an unbound map reads white (layer 3's element default is common_white).
float3 layer_emissive_texel(VSOut i, uint k, float3 layer0_texel) {
    if (pass_index == PASS_NONE) return layer0_texel;
    const MaterialPass p = material_pass(pass_index);
    const uint map = k == 0u ? p.layer1_emissive_map : (k == 1u ? p.layer2_emissive_map : p.layer3_emissive_map);
    if (map == PASS_NONE) return float3(1.0f, 1.0f, 1.0f);
    const EmissiveLayer l = p.emissive_layers[k];
    const uint flow_map = k == 0u ? p.flow1_map : (k == 1u ? p.flow2_map : PASS_NONE);
    float2 uv = i.uv;
    if (flow_map != PASS_NONE && l.flow_offset != 0.0f) {
        const float2 flow_uv = i.uv * l.flow_uv.xy + l.flow_uv.zw + float2(0.0f, l.flow_scroll_speed * shader_time);
        uv += (material_maps[flow_map].Sample(base_sampler, flow_uv).rg * 2.0f - 1.0f) * l.flow_offset;
    }
    uv = uv * l.uv.xy + l.uv.zw + float2(0.0f, l.scroll_speed * shader_time);
    const uint edge = (p.bits >> (PASS_LAYER_EDGE_SHIFT + 2u * k)) & 3u;
    if (edge == LAYER_EDGE_CLAMP) return material_maps[map].Sample(base_clamp_sampler, uv).rgb;
    if (edge == LAYER_EDGE_BORDER) return material_maps[map].Sample(base_border_sampler, uv).rgb;
    if (edge == LAYER_EDGE_CLAMP_V) return material_maps[map].Sample(base_clamp_v_sampler, uv).rgb;
    return material_maps[map].Sample(base_sampler, uv).rgb;
}

// Layer 0's emissive UV in the layered unlit PS [a9d6a6c0 .ll:1282-1309]: UV0 through the layer's
// uvtransform, displaced by (2 flow.rg - 1) x offset, the flowmap sampled through its own uvtransform
// of that UV. Without a pass row, UV0.
float2 layer0_emissive_uv(VSOut i) {
    if (pass_index == PASS_NONE) return i.uv;
    const MaterialPass p = material_pass(pass_index);
    const EmissiveLayer l = p.layer0_emissive;
    float2 uv = i.uv * l.uv.xy + l.uv.zw + float2(0.0f, l.scroll_speed * shader_time);
    if (p.flow0_map != PASS_NONE && l.flow_offset != 0.0f) {
        const float2 flow_uv = uv * l.flow_uv.xy + l.flow_uv.zw + float2(0.0f, l.flow_scroll_speed * shader_time);
        uv += (material_maps[p.flow0_map].Sample(base_sampler, flow_uv).rg * 2.0f - 1.0f) * l.flow_offset;
    }
    return uv;
}

// Layer k + 1's scaled mask, or layer 0's scaled height where the layer blends by that; an unbound map reads white.
float layer_height(VSOut i, uint k) {
    if (pass_index == PASS_NONE || k > 1u) return 1.0f;
    const MaterialPass p = material_pass(pass_index);
    const uint map = k == 0u ? p.mask1_map : p.mask2_map;
    const float r = map == PASS_NONE ? 1.0f : material_maps[map].Sample(base_sampler, i.uv).r;
    const float h = k == 0u ? saturate(p.height_scale * r + p.height_offset) : saturate(p.height_scale2 * r + p.height_offset2);
    return (p.bits & (k == 0u ? PASS_HEIGHT_INVERT : PASS_HEIGHT_INVERT2)) != 0u ? 1.0f - h : h;
}

float layer0_emissive_share(VSOut i) {
    if (pass_index == PASS_NONE) return 1.0f;
    const MaterialPass p = material_pass(pass_index);
    const float a1 = layer_emissive_weight(i.blend.x, p.mask1_map, i.uv, p.weight_scale, p.weight_offset, p.blend_fade,
                                           p.height_scale, p.height_offset, (p.bits & PASS_HEIGHT_INVERT) != 0u, p.emissive_blend);
    const float a2 = layer_emissive_weight(i.blend.y, p.mask2_map, i.uv, p.weight_scale2, p.weight_offset2, p.blend_fade2,
                                           p.height_scale2, p.height_offset2, (p.bits & PASS_HEIGHT_INVERT2) != 0u, p.emissive_blend2);
    return (1.0f - a1) * (1.0f - a2);
}

// The arena's horizon rings and far grid: an unlit flipbook alpha over a constant colour, faded by the
// layer weights; no lighting, no fog [LL/1003251956d3.ll:366-492, 3c3c81e77503, 669975a7b645, 7c4e15b3eb44].
// Layer 1 and 2's albedo alphas are multiplied by pow(0, 2.2) there, so they are dropped.
float backdrop_cell(BackdropLayer b, float f) {
    if (b.pingpong == 0u) return fmod(f, b.frames) + 0.001f;
    const float half_frames = 0.5f * b.frames;   // 0..62, 63, 62..1
    const float a = fmod(f, half_frames);
    return a + 0.001f + (1.0f - a * (2.0f / half_frames)) * (fmod(f, b.frames) - a);
}

float2 backdrop_uv(BackdropLayer b, float cell, float2 uv) {
    const float2 xy = float2(floor(fmod(cell, b.grid.x)), floor(cell / b.grid.x));
    return (xy + uv) / b.grid + float2(b.offset_u + b.scroll.x * shader_time, -b.scroll.y * shader_time);
}

float4 backdrop_ps(VSOut i, MaterialPass p) {
    const BackdropLayer b = p.backdrop;
    const float t = shader_time * b.rate + b.phase + b.offset_t;
    const float f0 = floor(t);
    Texture2D<float4> atlas = material_maps[p.backdrop_atlas];
    const float a = lerp(atlas.Sample(base_sampler, backdrop_uv(b, backdrop_cell(b, f0), i.uv)).a,
                         atlas.Sample(base_sampler, backdrop_uv(b, backdrop_cell(b, f0 + 1.0f), i.uv)).a, frac(t));
    const float a0 = saturate(pow(saturate(a), 2.2f));
    float w1 = 0.0f, w2 = 0.0f;
    if (b.weights >= 1u) w1 = saturate(i.blend.x);
    if (b.weights >= 2u && p.backdrop_noise != PASS_NONE) {
        const float noise = material_maps[p.backdrop_noise].Sample(base_sampler, i.uv * b.noise_uv).r;
        w2 = saturate(i.blend.y) * saturate(noise * b.noise_scale + b.noise_offset);
    }
    const float k = (1.0f - w1) * (1.0f - w2);
    const float alpha = k * a0;
    clip(alpha > 1e-4f ? 1.0f : -1.0f);
    float3 rgb = b.colour * k;
    if (b.clamp_rgb != 0u) rgb = clamp(rgb, 0.0f, 11000.0f);
    return float4(rgb, max(alpha, 0.0f));
}

// dyson's octagonal shell (0x0C219725472F852B, ps be09bd0b9f57.ll:571-629): a flow-distorted mask over the
// vertex colour, then the lit-translucent template (translucent_lighting.hlsli) on the albedo map's rgb.
// It is the only lit backdrop surface ported (backdrop_shaders.hpp kLitBackdropShaders).

float4 lit_backdrop_ps(VSOut i, MaterialPass p) {
    const float t = shader_time;
    const float2 flow = material_maps[p.lit_flow].Sample(base_sampler, float2(i.uv.x, i.uv.y + 0.1f * t)).xy;
    const float s = 0.03f * t;
    const float pingpong = floor(fmod(s, 2.0f)) * (1.0f - 2.0f * frac(s)) + frac(s);
    const float2 uv = (pingpong * 0.063f + 0.085f) * (flow * 2.0f - 1.0f) + i.uv;
    const float4 base = material_maps[p.lit_base].Sample(base_sampler, i.uv);
    const float mask = material_maps[p.lit_mask].Sample(base_sampler, uv + float2(0.01f * t, -4.37113873e-10f * t)).r;
    const float w = saturate(i.blend.x) * saturate(mask);
    const float3 emissive = i.vtxcol * float3(0.792107105f, 2.00999999f, 1.97548127f) * w;
    const float alpha = saturate(i.vtxalpha) * 0.35f * w + saturate(pow(saturate(base.a), 2.2f));
    if (alpha <= 9.99999975e-05f) discard;
    TranslucentSurface surface;
    surface.p = i.world;
    surface.n = normalize(i.normal);
    surface.albedo = base.rgb;
    surface.fresnel0 = 0.0f;
    // reflectioncb for a scene mesh-list draw: taken as the draw's LPIDX halves, 0 without a placement [I].
    TranslucentLightMasks masks;
    masks.light_mask = i.lpidx >> 16;
    masks.dirlight_mask = i.dlmask;
    const float3 lit = translucent_lighting(runtime_lights, rt_primary_count, rt_light_count, rt_level_slots, surface, masks,
                                            camera_pos, fog_density);
    return float4(max(lit + emissive, 0.0f), max(alpha, 0.0f));
}

// The goal's laser-filler sheets, unlit and additive (blend 8). Variant 0 [a7f0608f.ll]: rgb = radiance x
// COLOR.rgb x map.rgb, alpha = opacityscale x map.a. Variant 1 [adb1ccdd.ll:1250-1376, 3866-3868]: the
// map sampled twice at flow-displaced UVs, weighted by w = the layer1 blend of BLEND.x, and alpha
// lerps from layer0's base-colour alpha to the map's. Variant 1's lit layer0 term is not drawn: it is
// scaled by 1 - w, which the stock sheets' all-white BLEND makes 0 [I beyond them]. LODFADE is taken as 1
// and the soft depth fade (depthfade.distance) is not applied [I].
float4 fx_ps(VSOut i, MaterialPass p) {
    const FxLayer f = p.fx;
    Texture2D<float4> map = material_maps[p.fx_emissive];
    const float2 scroll = f.scroll * (f.scroll_speed * shader_time);
    float3 rgb = f.radiance * i.vtxcol;
    float4 e;
    float  alpha;
    if (f.flow == 0u) {
        e = map.Sample(base_sampler, i.uv * f.uv.xy + f.uv.zw + scroll);
        alpha = f.opacity * e.a;
    } else {
        float2 flow = float2(0.0f, 0.0f);
        if (p.flow1_map != PASS_NONE) {
            const float2 at = i.uv * f.flow_uv.xy + f.flow_uv.zw + float2(0.0f, f.flow_scroll_speed * shader_time);
            flow = material_maps[p.flow1_map].Sample(base_sampler, at).xy * 2.0f - 1.0f;
        }
        const float phase = shader_time * f.flow_speed + f.flow_offset;
        const float f0 = frac(phase);
        const float f1 = frac(phase + 0.5f);
        const float4 ea = map.Sample(base_sampler, (i.uv + flow * (f0 * f.flow_scale)) * f.uv.xy + f.uv.zw + scroll);
        const float4 eb = map.Sample(base_sampler, (i.uv + flow * (f1 * f.flow_scale)) * f.uv.xy + f.uv.zw + scroll);
        e = lerp(ea, eb, 2.0f * abs(0.5f - f0));
        const float w = saturate(saturate(f.weight_scale * i.blend.x + f.weight_offset) / max(f.blend_fade, 0.001f));
        rgb *= w * f.emissive_factor;
        float base_alpha = 1.0f;
        if (p.fx_base != PASS_NONE) {
            const float2 at = i.uv * f.base_uv.xy + f.base_uv.zw + f.base_scroll * (f.base_scroll_speed * shader_time);
            base_alpha = material_maps[p.fx_base].Sample(base_sampler, at).a;
        }
        alpha = f.opacity * lerp(base_alpha, e.a, w * f.opacity_factor);
    }
    return float4(rgb * e.rgb, max(alpha, 0.0f));
}

#define BP_PROGRAM_MAPS 16
#include "backdrop_programs.hlsli"
#ifndef ECHO_NO_PROGRAMS
#include "shader_programs_dispatch.hlsli"
#endif

// What an alpha-tested pass clips on. An unlit canvas receiver (emissive, no base colour) has no base colour
// alpha: its only alpha is the canvas RT's, so it clips there and the canvas's transparent texels leave the
// scene behind visible, as the game's scoreboard does. Other unlit alpha-tested materials keep the base colour
// test until the game's own pixel shader for them is read [INFERRED: UIALPHA.md].
float alpha_test_value(VSOut i, float base_alpha) {
    if ((law.flags & (LAW_HAS_BASE_COLOUR | LAW_HAS_EMISSIVE)) != LAW_HAS_EMISSIVE
        || (batch_bits & (BATCH_EMISSIVE_BOUND | BATCH_CANVAS_EMISSIVE)) != (BATCH_EMISSIVE_BOUND | BATCH_CANVAS_EMISSIVE)) return base_alpha;
    const float2 uv = (law.flags & LAW_LAYERED) != 0u ? layer0_emissive_uv(i) : layer0_map_uv(i);
    return law_unlit_alpha(law, emissive_map.Sample(base_sampler, uv).a);
}

// The emissive maps' share of the generic shading, layer by layer; `unlit_alpha` is what an unlit variant blends with.
float3 map_emissive(VSOut i, float eye_distance, out float unlit_alpha) {
    // The layered unlit PS adds layer 0 unweighted [a9d6a6c0 .ll:1375]; the lit PS's layer blend takes its share.
    const bool layered = (law.flags & LAW_LAYERED) != 0u;
    const bool unlit = (law.flags & LAW_HAS_BASE_COLOUR) == 0u;
    const float4 t = emissive_map.Sample(base_sampler, layered && unlit ? layer0_emissive_uv(i) : layer0_map_uv(i));
    // The game fades a board away in front of a player who comes close. While editing it stays, or it could not be worked on.
    if ((batch_bits & BATCH_CANVAS_EMISSIVE) != 0u && (game_view & GAME_VIEW) == 0u)
        eye_distance = max(eye_distance, max(law.near_end, law.near_start + 0.01f));
    float3 emissive = law_emissive(law, t.rgb, i.vtxcol, eye_distance) * (layered ? 1.0f : layer0_emissive_share(i));
    if (layered) {
        [unroll] for (uint k = 0u; k < 3u; ++k) {
            const MaterialLayerLaw l = batch_layers[law.layer_row * 3u + k];
            const float w = law_layer_weight(l, i.blend[k], unlit ? 1.0f : layer_height(i, k));
            if ((l.flags & LAYER_COVERS) != 0u) emissive *= 1.0f - w;
            emissive += law_layer_emissive(law, l, layer_emissive_texel(i, k, t.rgb), i.vtxcol, w, eye_distance);
        }
    }
    unlit_alpha = law_unlit_alpha(law, t.a);
    return emissive;
}

// Everything the surface gives off, from a distance where no fade dims it.
float3 thumbnail_glow(VSOut i) {
    const float  from = (law.flags & LAW_FADE_FAR) != 0u ? law.far_start : 1e6f;
    const float3 to_eye = normalize(camera_pos - i.world);
    if (pass_index != PASS_NONE && (material_pass(pass_index).bits & PASS_GLOW_ONLY) != 0u) return glow_emissive(i, to_eye, 1e6f);
    float3 glow = float3(0.0f, 0.0f, 0.0f);
    float  unlit_alpha;
    if ((batch_bits & BATCH_EMISSIVE_BOUND) != 0u) glow = map_emissive(i, from, unlit_alpha);
    rim_emissive_at(i, to_eye, glow);
    return glow;
}

// ThumbnailLighting::TopSun: from above and a little from the eye, the same at every place of a map.
float top_sun_light(VSOut i) {
    float3 n = normalize(i.normal);
    if (dot(n, camera_pos - i.world) < 0.0f) n = -n;
    const float3 sun = normalize(float3(0.0f, 1.0f, 0.0f) - 0.45f * eye_forward);
    const float light = lerp(0.25f, 0.45f, n.y * 0.5f + 0.5f) + 0.7f * saturate(dot(n, sun));
    // Seen from a corner, a box's two sides face this light alike; one pair darker keeps their edge visible.
    return (game_view & GAME_VIEW_WORK_LIGHT) != 0u ? light * (1.0f - 0.3f * n.x * n.x) : light;
}

// unit_target1: the colour came from a program whose stock PS writes SV_Target1 = (1, 1, 1, 1).
// A Content thumbnail: the surface's own colour under a fixed light, whatever the level's lighting, its shader
// program or its pass kind, so no prop draws black for want of the GI or volumes it was authored under.
float4 thumbnail_shade(VSOut i, bool top_sun) {
    const float4 base_texel = shade_mode == SHADE_TEXTURED ? base_colour_map.Sample(base_sampler, layer0_map_uv(i))
                                                           : float4(i.col.rgb, 1.0f);
    if ((batch_bits & BATCH_ALPHA_TEST) != 0u) clip(alpha_test_value(i, base_texel.a) - alpha_cutoff);
    float3 albedo = i.col.rgb;
    if (shade_mode == SHADE_TEXTURED) {
        // A program's law row can carry a zero tint its own shading never multiplies by; a visible map wins.
        // Only the tint decides: a dark map under a real tint is dark too, and must not fall back to the map alone.
        const bool has_tint = any(law_albedo(law, float3(1.0f, 1.0f, 1.0f)) > 0.0f);
        albedo = has_tint ? law_albedo(law, base_texel.rgb) : base_texel.rgb;
    }
    float3 glow = thumbnail_glow(i);
    glow /= max(1.0f, max(glow.r, max(glow.g, glow.b)));   // a strong glow keeps its colour instead of clipping to white
    if ((game_view & GAME_VIEW_WORK_LIGHT) != 0u) glow /= 0.5f;   // preview_d3d12.cpp kWorkLight dims the light, not what glows
    // An unlit, emissive-only material: the glow is the picture, the dimmed body only its outline.
    if ((batch_bits & BATCH_EMISSIVE_BOUND) != 0u && (law.flags & (LAW_HAS_BASE_COLOUR | LAW_HAS_EMISSIVE)) == LAW_HAS_EMISSIVE) albedo *= 0.25f;
    const float light = top_sun ? top_sun_light(i) : 1.0f;
    const float alpha = (batch_bits & BATCH_TRANSLUCENT) != 0u ? saturate(opacity * base_texel.a) * i.col.a : i.col.a;
    return float4(albedo * light + glow, alpha);
}

// The game's fog tail on an editor-law radiance output; a display-referred frame has no radiance to fog.
float4 law_fog(VSOut i, float4 c) {
    if (radiance_frame == 0u) return c;
    return float4(max(bpl_perframe_fog(c.rgb, distance(camera_pos, i.world), i.world.y), 0.0f), c.a);
}

float even_light(VSOut i) { return top_sun_light(i) * (kEvenLight / exp2(k_exposure)); }

float4 shade_forward(VSOut i, out bool unit_target1) {
    unit_target1 = false;
#ifdef ECHO_SHADER_SALT
    if (i.clip.x == -float(ECHO_SHADER_SALT)) discard;   // never true: SV_Position.x >= 0
#endif
    if (shade_mode == SHADE_SELECTION) return display_referred(float3(1.0f, 0.45f, 0.05f), 1.0f);
    if (shade_mode == SHADE_STALE_HATCH) {
        clip(stale_hatch_coverage(i.clip.xy) - 0.5f);
        return display_referred(kStaleHatchColour, 1.0f);
    }
    if (shade_mode == SHADE_HIDDEN_IN_GAME) {
        clip(hidden_in_game_coverage(i.clip.xy) - 0.5f);
        return display_referred(kHiddenInGameColour, 1.0f);
    }
    // Unshaded on purpose: the flag has to be one exact colour in the frame so a test can count it,
    // and a shaded checker would fade into the geometry it is warning about.
    if (shade_mode == SHADE_MISSING) {
        uint2 cell = uint2(i.clip.xy) / 16u;
        return display_referred(((cell.x + cell.y) & 1u) != 0u ? float3(1.0f, 0.0f, 1.0f) : float3(0, 0, 0),
                                1.0f);
    }
    // The engine draws no mesh without a material (it builds every draw's from its scene
    // resource), so Game View leaves such a batch out; elsewhere it keeps its class hue.
    const bool game = (game_view & GAME_VIEW) != 0u;
    const bool probe = (game_view & GAME_VIEW_PLACEHOLDER_PROBE) != 0u;
    if ((batch_bits & BATCH_NO_MATERIAL) != 0u) {
        if (game) discard;
        if (probe) return display_referred(kPlaceholderProbe, 1.0f);
    }
    // A flat batch outside Game View takes its class hue; in Game View its material's constants
    // alone, as the element's PS without a base-colour input [I].
    if (probe && shade_mode == SHADE_FLAT && !game) return display_referred(kPlaceholderProbe, 1.0f);
    if ((game_view & (GAME_VIEW_THUMB_FULLBRIGHT | GAME_VIEW_THUMB_TOP_SUN)) != 0u) return thumbnail_shade(i, (game_view & GAME_VIEW_THUMB_TOP_SUN) != 0u);
#ifdef ECHO_PROGRAM_CHUNK
    // A chunk's pipeline states draw only shader-program batches (Preview::program_chunk), whose passes carry
    // none of the other pass kinds: without the generic shading the driver compiles a chunk in a fraction of the time.
    unit_target1 = (material_pass(pass_index).bits & PASS_UNIT_TARGET1) != 0u;
    bp_emissive_on = (game_view & GAME_VIEW_EMISSIVE_OFF) == 0u;
    return sp_program(i, material_pass(pass_index));
#else
    if (pass_index != PASS_NONE && (material_pass(pass_index).bits & PASS_BACKDROP) != 0u)
        return backdrop_ps(i, material_pass(pass_index));
    if (pass_index != PASS_NONE && (material_pass(pass_index).bits & PASS_FX) != 0u)
        return fx_ps(i, material_pass(pass_index));
    if (pass_index != PASS_NONE && (material_pass(pass_index).bits & PASS_LIT_BACKDROP) != 0u)
        return lit_backdrop_ps(i, material_pass(pass_index));
    if (pass_index != PASS_NONE && (material_pass(pass_index).bits & PASS_PROGRAM) != 0u) {
        unit_target1 = bp_unit_target1(material_pass(pass_index));
        return bp_program(i, material_pass(pass_index));
    }
    // A shader program shades from its own maps, so a batch with no base-colour map (SHADE_FLAT) runs it too,
    // as the stock PS does.
#ifndef ECHO_NO_PROGRAMS
    if (pass_index != PASS_NONE && (material_pass(pass_index).bits & PASS_SHADER_PROGRAM) != 0u) {
        unit_target1 = (material_pass(pass_index).bits & PASS_UNIT_TARGET1) != 0u;
        bp_emissive_on = (game_view & GAME_VIEW_EMISSIVE_OFF) == 0u;
        return sp_program(i, material_pass(pass_index));
    }
#endif
    if (pass_index != PASS_NONE) unit_target1 = (material_pass(pass_index).bits & PASS_UNIT_TARGET1) != 0u;

    float3 to_surface = normalize(i.world - camera_pos);
    float  shade = saturate(dot(normalize(i.normal), -to_surface));

    // The sampler has already decoded sRGB to linear when the format said so. Nothing here does.
    const float4 base_texel = shade_mode == SHADE_TEXTURED ? base_colour_map.Sample(base_sampler, layer0_map_uv(i))
                                                           : float4(i.col.rgb, 1.0f);
    if ((batch_bits & BATCH_ALPHA_TEST) != 0u) clip(alpha_test_value(i, base_texel.a) - alpha_cutoff);
    float3 albedo = shade_mode == SHADE_TEXTURED ? law_albedo(law, base_texel.rgb)
                    : game                        ? law_albedo(law, float3(1.0f, 1.0f, 1.0f))
                                                  : i.col.rgb;
    const float alpha = (batch_bits & BATCH_TRANSLUCENT) != 0u ? saturate(opacity * base_texel.a) * i.col.a
                                                               : i.col.a;
    const bool selected = (i.flags & INSTANCE_SELECTED) != 0u;

    // Emissive is linear HDR radiance added to the lit terms [ps_09.ll:4929-4931], so it exists
    // only in the radiance frame; a level with no lighting input keeps its display-referred unlit frame.
    const bool emits = radiance_frame != 0u && (law.flags & LAW_HAS_EMISSIVE) != 0u;
    float3 emissive = float3(0.0f, 0.0f, 0.0f);
    float  unlit_alpha = 1.0f;
    if (emits && (batch_bits & BATCH_EMISSIVE_BOUND) != 0u) {
        emissive = map_emissive(i, distance(camera_pos, i.world), unlit_alpha);
    }
    if (radiance_frame != 0u && pass_index != PASS_NONE && (material_pass(pass_index).bits & PASS_GLOW_ONLY) != 0u)
        return law_fog(i, float4(glow_emissive(i, -to_surface, distance(camera_pos, i.world)), 1.0f));
    const bool rims = radiance_frame != 0u && rim_emissive_at(i, -to_surface, emissive);
    // The unlit variant (ps_08) has no base colour and no lighting: its output is the emissive.
    if (emits && (law.flags & LAW_HAS_BASE_COLOUR) == 0u) {
        return law_fog(i, float4(emissive, (batch_bits & BATCH_TRANSLUCENT) != 0u ? unlit_alpha : 1.0f));
    }
    if (selected && radiance_frame == 0u) return display_referred(albedo, alpha);
    // The even light is radiance too: the glow layers blend onto this surface, and a display colour would turn to noise under them.
    if (selected && (batch_bits & BATCH_TRANSLUCENT) == 0u) return float4(albedo * even_light(i) + emissive, alpha);
    if (i.lightset >= 0) {
        // diffuseGI = occlusion * (1/PI) * albedo * k_world_ambient * E, occlusion's default 1.0
        // [ps_09.ll:2764-2769]
        const float3 n = normalize(i.normal);
        const bool reads_gi = pass_index == PASS_NONE || (material_pass(pass_index).bits & PASS_NO_BAKED_GI) == 0u;
        const float3 e = !reads_gi       ? float3(0.0f, 0.0f, 0.0f)
                         : i.lightk == 5u ? gi_irradiance_basis5(i.lightuv, i.lightset, n, i.tangent)
                         : i.lightk == 1u ? gi_irradiance_dc(i.lightuv, i.lightset)
                                          : gi_irradiance(i.lightuv, i.lightset, n);
        // The runtime lights add after GI and emissive [ps_09.ll:4929-4997]. The masks sit at LIGHTUV.xyz;
        // DirOcc reads 1 where LIGHTUV is all zero [:2980-2985]. A map the page leaves to the engine
        // default is not bound here, and its lights draw unmasked (BK14.md).
        const float3 lm = float3(i.lightuv, float(i.lightset));
        float dir_occ = 1.0f;
        float pun_occ = 1.0f;
        if ((rt_occlusion_bound & 1u) != 0u && any(lm != 0.0f)) dir_occ = dir_occ_map.SampleLevel(lightmap_sampler, lm, 0);
        if ((rt_occlusion_bound & 2u) != 0u) pun_occ = pun_occ_map.SampleLevel(lightmap_sampler, lm, 0);
        const LitSurface s = lit_surface(i, albedo);
        const float3 direct = runtime_direct_at(i, n, s, RT_LIGHTS_STATIC, rt_primary_slot, dir_occ, pun_occ);
        return law_fog(i, float4(max(0.31830987f * s.diff_colour * world_ambient * e, 0.0f) + emissive + direct
                                     + ambient_spec_at(i, n, s) + sh_spec_at(i, n, s),
                                 alpha));
    }
    if (i.volume < volume_count) {
        const float3 n = normalize(i.normal);
        const LitSurface s = lit_surface(i, albedo);
        const float3 lit = volume_term(i.volume, i.world, n, s.diff_colour);
        // Only moving actors are volume-lit here, and they draw with the PREVPOSITION PS family: 211 of
        // the 228 volume-lit PREVPOSITION shaders gate every light on forward 0x8 (SGLightParams 0x40,
        // set on all 771 stock lights), so the sun adds on top of the probe SH (PREVIEW_C2.md). The
        // directional comes from the irradiance cbuffer with no dl slot test (INFERRED to be the primary
        // light, BK14.md fix round).
        const float2 shadows = volume_shadows(i.volume, i.world);
        const float3 direct = runtime_direct_at(i, n, s, RT_LIGHTS_STATIC, RT_DIR_SLOT_ANY, shadows.x, shadows.y);
        return law_fog(i, float4(max(lit, 0.0f) + emissive + direct + ambient_spec_at(i, n, s), alpha));
    }
    // A static without a lightmap row samples the engine's black default lightmap and volumes
    // (volume_scene.hpp): indirect diffuse 0, emissive kept.
    if (i.volume == VOLUME_ENGINE_DEFAULT) return law_fog(i, float4(emissive, alpha));
    if (emits || rims) return law_fog(i, float4(emissive, alpha));
    return display_referred(albedo * shade, alpha);
#endif
}

float4 dim_unselected(VSOut i, float4 colour) {
    if ((game_view & GAME_VIEW_DIM_UNSELECTED) != 0u && (i.flags & INSTANCE_SELECTED) == 0u) colour.rgb *= 0.3f;
    // Read-only layers read as context, not content: half desaturated and dimmed, when the user asks for it.
    if ((i.flags & INSTANCE_LAYER) != 0u && (game_view & GAME_VIEW_DIM_LAYERS) != 0u) {
        const float grey = dot(colour.rgb, float3(0.2126f, 0.7152f, 0.0722f));
        colour.rgb = lerp(colour.rgb, grey.xxx, 0.5f) * 0.55f;
    }
    if ((i.flags & INSTANCE_PREVIEW_CULLED) != 0u && (game_view & GAME_VIEW_PREVIEW_GHOST) != 0u) {
        const float grey = dot(colour.rgb, float3(0.2126f, 0.7152f, 0.0722f));
        colour.rgb = grey * float3(0.25f, 0.35f, 0.6f);
    }
    return colour;
}

// What an object without finished lighting shows at least. Its static shader program knows only the lightmap it does not
// have yet and draws black, so it takes the light volume at its place and, while editing, never less than a dim neutral light.
float3 unfinished_light(VSOut i) {
    const float3 volume = i.volume < volume_count ? volume_term(i.volume, i.world, normalize(i.normal), thumbnail_shade(i, false).rgb) : 0.0f;
    if ((game_view & GAME_VIEW) != 0u) return volume;
    return max(volume, thumbnail_shade(i, true).rgb * (kUnfinishedLight / exp2(k_exposure)));
}

// View > Debug. The editor's own marks (selection, hatches, the missing-texture flag) keep their colours.
// The frame is display-referred while a debug view is on (preview_d3d12.cpp), so nothing here is encoded.
bool debug_view_colour(VSOut i, out float4 colour) {
    colour = float4(0.0f, 0.0f, 0.0f, 1.0f);
    const uint debug = game_view & (GAME_VIEW_DEBUG_UNLIT | GAME_VIEW_DEBUG_NORMALS | GAME_VIEW_DEBUG_OVERDRAW);
    if (debug == 0u || shade_mode > SHADE_TEXTURED) return false;
    if ((debug & GAME_VIEW_DEBUG_OVERDRAW) != 0u) {
        colour = float4(0.10f, 0.04f, 0.02f, 1.0f);
        return true;
    }
    colour = thumbnail_shade(i, false);   // its alpha test too, so a cut-out keeps its holes
    if ((debug & GAME_VIEW_DEBUG_NORMALS) != 0u) colour.rgb = normalize(i.normal) * 0.5f + 0.5f;
    return true;
}

// The colour passes only: the id replays and depth passes call shade_forward, so picking is the same in every view.
float4 forward_colour(VSOut i, out bool unit_target1) {
    unit_target1 = false;
    float4 debug;
    if (debug_view_colour(i, debug)) return debug;
    float4 colour = shade_forward(i, unit_target1);
    const bool even = radiance_frame != 0u && (i.flags & INSTANCE_SELECTED) != 0u && (batch_bits & BATCH_TRANSLUCENT) == 0u;
    if (!even && radiance_frame != 0u && (game_view & GAME_VIEW_LIVE) != 0u && (i.flags & INSTANCE_PROBE_LIT) != 0u && colour.r >= 0.0f)
        colour.rgb = max(colour.rgb, unfinished_light(i));
    // A shader program takes no other light than the map's, so a selected one is only kept from going dark.
    if (even && pass_index != PASS_NONE && (material_pass(pass_index).bits & (PASS_PROGRAM | PASS_SHADER_PROGRAM)) != 0u && colour.r >= 0.0f)
        colour.rgb = max(colour.rgb, thumbnail_shade(i, true).rgb * (kEvenLight / exp2(k_exposure)));
    return colour;
}

float4 ps_forward(VSOut i) : SV_Target0 {
    bool unit_target1;
    return dim_unselected(i, forward_colour(i, unit_target1));
}

// The alpha-tested depth prepasses: shade_forward's discards up to and including its alpha test, and nothing
// it shades. Only a pass that takes none of the program, backdrop or fx branches draws with it
// (preview_d3d12.cpp clips_like_base_colour); those branches clip on their own terms.
void ps_depth_clip(VSOut i) {
    if (shade_mode == SHADE_SELECTION || shade_mode == SHADE_MISSING) return;
    if (shade_mode == SHADE_STALE_HATCH) {
        clip(stale_hatch_coverage(i.clip.xy) - 0.5f);
        return;
    }
    if (shade_mode == SHADE_HIDDEN_IN_GAME) {
        clip(hidden_in_game_coverage(i.clip.xy) - 0.5f);
        return;
    }
    if ((batch_bits & BATCH_NO_MATERIAL) != 0u) {
        if ((game_view & GAME_VIEW) != 0u) discard;
        if ((game_view & GAME_VIEW_PLACEHOLDER_PROBE) != 0u) return;
    }
    // shade_forward's own test: an untextured mode's base alpha is 1, and a canvas receiver still clips on its RT.
    if ((batch_bits & BATCH_ALPHA_TEST) != 0u) {
        const float base_alpha = shade_mode == SHADE_TEXTURED ? base_colour_map.Sample(base_sampler, layer0_map_uv(i)).a : 1.0f;
        clip(alpha_test_value(i, base_alpha) - alpha_cutoff);
    }
}

// WARP validation runs only (preview_d3d12.cpp validation_flat_shading): the prepass's discards, the base colour unlit.
float4 validation_colour(VSOut i) {
    ps_depth_clip(i);
    const float4 texel = shade_mode == SHADE_TEXTURED ? base_colour_map.Sample(base_sampler, layer0_map_uv(i)) : float4(i.col.rgb, 1.0f);
    return display_referred(texel.rgb, i.col.a);
}

float4 ps_validation_colour(VSOut i) : SV_Target0 { return validation_colour(i); }

// Render sanity's draw ids (preview.hpp CapturedFrame::draw_ids): the forward draws replayed over the
// finished depth with their own discards, so a pixel keeps the last draw that wrote it. 0: no draw;
// PASS_NONE: a draw without a pass row; else its batch + 1. Each PSO writes one channel: .x here, where a
// translucent draw claims the pixel only at alpha >= 0.5; .y in a translucent draw's second replay
// (ps_draw_id_translucent) at any alpha the stock keeps, so a pixel only faint glass covers still has a draw.
uint draw_id_of_pass() {
    return pass_index == PASS_NONE ? PASS_NONE : pass_index + 1u;
}

uint2 ps_draw_id(VSOut i) : SV_Target0 {
    bool unit_target1;
    const float alpha = shade_forward(i, unit_target1).a;
    if ((batch_bits & BATCH_TRANSLUCENT) != 0u && alpha < 0.5f) discard;
    return draw_id_of_pass().xx;
}

uint2 ps_draw_id_translucent(VSOut i) : SV_Target0 {
    bool unit_target1;
    if (shade_forward(i, unit_target1).a <= 1e-4f) discard;
    return draw_id_of_pass().xx;
}

// Blend 12, ONE + SRC1_COLOR: the glass shader writes its shaded colour with alpha 1 to target 0 and
// the transmittance of what is behind to target 1 [0x15452003B5EDFAB6 e22: Target1 = saturate(scale *
// tint * map), less its fresnel share toward grazing]. An unlit backdrop or shader program writes target 1 = 1,
// so it adds to what is behind (ps_9E25CFA6134CFE4D_e000_d1c5fcc29ad8.ll:158-161).
struct DualSourceOut {
    float4 colour : SV_Target0;
    float4 behind : SV_Target1;
};

DualSourceOut ps_validation_colour_dual(VSOut i) {
    DualSourceOut o;
    o.colour = validation_colour(i);
    o.behind = float4(1.0f, 1.0f, 1.0f, 1.0f);
    return o;
}

// ps_988956CF25550967_e000_158f76c8dc56.ll (and ps_4B342F962C003039_e000_33512f4f1464.ll), the SV_Target1 slice:
// the map at UV 1 times its scale, less the fresnel share pow(|1 - V.N|, power) on the normal-mapped N; no
// facing flip, so from behind (V.N < 0) the share clamps to 1 and nothing shows through.
float3 stock_transmittance(VSOut i, MaterialPass p) {
    const BplFrame f = bpl_frame(i);
    const float3 n = bpl_mapped_normal(f, bp_tex(p, 1u, i.uv).rg);
    const float fresnel = clamp(pow(abs(1.0f - dot(f.v, n)), bp_matparam(p, 4u)), 0.0f, 1.0f);
    return saturate(bp_tex(p, 0u, i.uv).rgb * bp_matparam(p, 0u) * (1.0f - fresnel));
}

DualSourceOut ps_forward_dual_source(VSOut i) {
    DualSourceOut o;
    bool unit_target1;
    o.colour = float4(dim_unselected(i, forward_colour(i, unit_target1)).rgb, 1.0f);
    if (pass_index != PASS_NONE && (material_pass(pass_index).bits & PASS_COMPUTED_TARGET1) != 0u) {
        o.behind = float4(bp_target1, 1.0f);
        return o;
    }
    if (pass_index != PASS_NONE && (material_pass(pass_index).bits & PASS_STOCK_TRANSMITTANCE) != 0u) {
        o.behind = float4(stock_transmittance(i, material_pass(pass_index)), 1.0f);
        return o;
    }
    if (unit_target1) {
        o.behind = float4(1.0f, 1.0f, 1.0f, 1.0f);
        return o;
    }
    float3 t = saturate(transmittance);
    if ((batch_bits & BATCH_FRESNEL) != 0u) {
        const float n_dot_v = saturate(dot(normalize(i.normal), normalize(camera_pos - i.world)));
        t -= t * pow(1.0f - n_dot_v, 4.0f * fresnel_factor + 1.0f);
    }
    o.behind = float4(t, 1.0f);
    return o;
}

// ── The editor overlay: floor grid, level bounds, world axes, selection box ──────────────────────
struct LineIn {
    float3 pos : POSITION;
    float4 col : COLOR0;
};

struct LineOut {
    float4 clip : SV_Position;
    float4 col  : COLOR0;
};

LineOut vs_overlay(LineIn v) {
    LineOut o;
    o.clip = mul(view_proj, float4(v.pos, 1.0f));
    o.col = v.col;
    return o;
}

float4 ps_overlay(LineOut i) : SV_Target0 { return i.col; }
