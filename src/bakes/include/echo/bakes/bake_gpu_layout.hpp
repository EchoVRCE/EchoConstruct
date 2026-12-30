#pragma once

// StructuredBuffer layouts the GPU baker uploads (BAKE design 4.6). Mirrored field for field in
// src/renderer/shaders/bake_layout.hlsli; BK3's test compares every stride from dxc reflection
// with the sizes asserted here.

#include <echo_contracts.hpp>

namespace echo::bakes::gpu {

struct Vertex      { f32 pos[3]; f32 nrm[3]; f32 tan[4]; f32 uv0[2]; };
struct Geometry    { u32 first_index; u32 index_count; u32 vertex_base; u32 material; };   // one per (mesh, range)
// flags: bakes::InstanceFlag in bits 0-15, the placement's LightMaskBitFlags in 16-31. owner: its first TLAS row.
struct Instance    { f32 world[12]; f32 normal_world[12]; u32 geometry_base; u32 geometry_count; u32 flags; u32 set;
                     u32 owner; f32 emissive_tint[3];
                     f32 emission_gain; f32 pad[3]; };   // emission_gain: bakes::lod_emission_gains
struct Material    { u32 albedo_tex; u32 alpha_tex; u32 emissive_tex; u32 flags; f32 albedo[3]; f32 alpha_cutoff;
                     f32 emissive[3]; f32 pad; f32 uv_scale[2]; f32 uv_offset[2]; };
// bits: 0-7 LightKind, 8-15 LightRoute, 16 bounce_in_gi, 17 kLightPunOccChannel, 18 kLightBakedSpot. radiance = colour * intensity. The rest is
// BakeLight's punctual law (BK-L): cos_cone = cone_cos_outer (-1 unless a spot), flags = SGLightParams +0,
// light_mask = SGLightParams +0xD4. region_count > 0 confines the light to the union of LightRegion rows
// [region_first, region_first + region_count); 0 leaves it unconfined.
inline constexpr u32 kLightPunOccChannel = 1u << 17;
inline constexpr u32 kLightBakedSpot = 1u << 18;      // bakes::baked_spot: the fitted baked profile, not the runtime cone
struct Light       { f32 pos[3]; f32 range; f32 dir[3]; f32 cos_cone; f32 radiance[3]; u32 bits;
                     f32 fade_range; f32 atten_exponent; f32 cos_cone_inner; f32 spot_falloff;
                     f32 offset_start; f32 offset_dist; u32 flags; u32 light_mask;
                     u32 region_first; u32 region_count; f32 baked_scale; f32 baked_exponent;
                     u32 fixtures[4]; };   // the owner TLAS rows of its housings, smallest first; kNoIndex pads (DxrBaker sets them)
// An oriented box as the row-major 3x4 map from world space onto its [-1, 1]^3 local cube.
struct LightRegion { f32 to_unit[12]; };
// interior: a = left, b = right; leaf: a = first emitter | 0x80000000, b = count;
// lo/hi = emitter bounds expanded by range (range culling); centre/radius = a sphere around the
// emitters themselves, the d and r of the importance power / max(d^2, r^2)
struct LightNode   { f32 lo[3]; u32 a; f32 hi[3]; u32 b; f32 centre[3]; f32 radius; f32 axis[3]; f32 power;
                     f32 cos_theta_o; f32 cos_theta_e; u32 pad[2]; };
struct Emitter     { u32 kind; u32 index; u32 tri_first; u32 tri_count; };   // kind 0 light, 1 emissive cluster
struct EmissiveTri { u32 instance; u32 geometry; u32 prim; f32 cdf; };
// The GI pass's emissive NEE (gi_pass.cpp). A cluster is one (TLAS row, geometry) of an emissive
// material; its triangles are EmissiveTri rows {row, geometry, prim, area CDF}. `trail` bit i says the
// descent from the root went right at depth i, so a BSDF hit can re-evaluate its pick probability.
struct EmissiveNode    { f32 centre[3]; f32 radius; f32 power; u32 a; u32 b; u32 pad; };   // leaf: a = cluster | 0x80000000
struct EmissiveCluster { u32 row; u32 geometry; u32 tri_first; u32 tri_count; f32 area; u32 trail; u32 depth; u32 pad; };
struct Texel       { f32 pos[3]; u32 instance; f32 nrm[3]; f32 world_size; f32 tan[4]; };   // instance kNoIndex = out of chart
// A point-chart texel has world_size < 0 and tan[0], tan[1] holding (as u32 bits) its first PointSample
// row and their count (bake_layout.hlsli).
struct PointSample { f32 pos[3]; u32 pad0; f32 nrm[3]; u32 pad1; };   // world; equal-area surface points
struct Accum       { f32 sh[27]; f32 bent[4]; f32 dir_occ; f32 pun_occ; f32 samples; f32 inside; f32 pad; };   // sh[k*3+c]
// The GI pass's emitter share of Accum.sh (texel NEE, InGi direct, MIS-weighted emission at the first hit)
// and its count of first rays that met a back face: the fit's filter keeps the two shares apart. dc_lum and
// dc_lum_sq sum each sample's emitter-share DC luminance and its square: the filter's per-texel variance.
struct DirectAccum { f32 sh[27]; f32 back_hits; f32 dc_lum; f32 dc_lum_sq; };
struct VolumeProbe { f32 pos[3]; u32 volume; };
struct TileConstants { u32 set; u32 texel_first; u32 texel_count; u32 sample_first; u32 sample_count; u32 bounces;
                       u32 pass; u32 flags; };   // root constants

static_assert(sizeof(Vertex) == 48);
static_assert(sizeof(Geometry) == 16);
static_assert(sizeof(Instance) == 144);
static_assert(sizeof(Material) == 64);
static_assert(sizeof(Light) == 112);
static_assert(sizeof(LightRegion) == 48);
static_assert(sizeof(LightNode) == 80);
static_assert(sizeof(Emitter) == 16);
static_assert(sizeof(EmissiveTri) == 16);
static_assert(sizeof(EmissiveNode) == 32);
static_assert(sizeof(EmissiveCluster) == 32);
static_assert(sizeof(Texel) == 48);
static_assert(sizeof(PointSample) == 32);
static_assert(sizeof(Accum) == 144);
static_assert(sizeof(DirectAccum) == 120);
static_assert(sizeof(VolumeProbe) == 16);
static_assert(sizeof(TileConstants) == 32);

}  // namespace echo::bakes::gpu
