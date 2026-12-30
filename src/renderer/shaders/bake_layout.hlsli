#ifndef ECHO_BAKE_LAYOUT_HLSLI
#define ECHO_BAKE_LAYOUT_HLSLI

// StructuredBuffer layouts the GPU baker reads (BAKE design 4.6). Mirrors
// src/bakes/include/echo/bakes/bake_gpu_layout.hpp field for field. The strides below are asserted
// here by dxc (bake_layout_check.hlsl is compiled on every build) and against sizeof() on the C++
// side by bake_seams_tests, which reads these lines.

struct BakeVertex      { float3 pos; float3 nrm; float4 tan; float2 uv0; };
struct BakeGeometry    { uint first_index; uint index_count; uint vertex_base; uint material; };
struct BakeInstance    { float world[12]; float normal_world[12]; uint geometry_base; uint geometry_count; uint flags;
                         uint set; uint owner; float3 emissive_tint; float emission_gain; float3 pad; };
struct BakeMaterial    { uint albedo_tex; uint alpha_tex; uint emissive_tex; uint flags; float3 albedo;
                         float alpha_cutoff; float3 emissive; float pad; float2 uv_scale; float2 uv_offset; };
// bits: 0-7 LightKind, 8-15 LightRoute, 16 bounce_in_gi; then the punctual law (see the C++ mirror)
struct BakeLight       { float3 pos; float range; float3 dir; float cos_cone; float3 radiance; uint bits;
                         float fade_range; float atten_exponent; float cos_cone_inner; float spot_falloff;
                         float offset_start; float offset_dist; uint flags; uint light_mask;
                         uint region_first; uint region_count; float baked_scale; float baked_exponent;
                         uint4 fixtures; };
struct BakeLightRegion { float4 to_unit[3]; };   // rows of the world -> [-1, 1]^3 map
// interior: a = left, b = right; leaf: a = first emitter | 0x80000000, b = count; centre/radius bound
// the emitters themselves, lo/hi the points they reach (see the C++ mirror)
struct BakeLightNode   { float3 lo; uint a; float3 hi; uint b; float3 centre; float radius; float3 axis; float power;
                         float cos_theta_o; float cos_theta_e; uint pad[2]; };
struct BakeEmitter     { uint kind; uint index; uint tri_first; uint tri_count; };
struct BakeEmissiveTri { uint instance; uint geometry; uint prim; float cdf; };
// the GI pass's emissive NEE tree and clusters (see the C++ mirror)
struct BakeEmissiveNode    { float3 centre; float radius; float power; uint a; uint b; uint pad; };
struct BakeEmissiveCluster { uint row; uint geometry; uint tri_first; uint tri_count; float area; uint trail; uint depth;
                             uint pad; };
struct BakeTexel       { float3 pos; uint instance; float3 nrm; float world_size; float4 tan; };
// A point-chart texel (world_size < 0): every vertex of its meshes reads this one texel, so it holds
// their whole surface. asuint(tan.x) and asuint(tan.y) are its first BakePointSample row and their
// count; sample s is taken at row s % count, and |world_size| is one row's share of the surface.
struct BakePointSample { float3 pos; uint pad0; float3 nrm; uint pad1; };
struct BakeAccum       { float sh[27]; float4 bent; float dir_occ; float pun_occ; float samples; float inside;
                         float pad; };
static const uint kBakeInstanceOccluder = 1u;   // BakeInstance.flags: bakes::kOccluder
static const uint kBakeInstanceNew = 4u;        // bakes::kNewInstance: placed in the editor, not stock
static const uint kBakeInstanceNoEmission = 8u; // bakes::kNoEmission
static const uint kBakeInstanceRuntimeSurface = 16u; // bakes::kRuntimeSurface: emits its luminance in grey
uint bake_instance_light_mask(BakeInstance ins) { return ins.flags >> 16; }   // its LightMaskBitFlags
struct BakeDirectAccum { float sh[27]; float back_hits; float dc_lum; float dc_lum_sq; };
struct BakeVolumeProbe { float3 pos; uint volume; };
struct BakeTileConstants { uint set; uint texel_first; uint texel_count; uint sample_first; uint sample_count;
                           uint bounces; uint pass; uint flags; };

_Static_assert(sizeof(BakeVertex) == 48, "BakeVertex stride");
_Static_assert(sizeof(BakeGeometry) == 16, "BakeGeometry stride");
_Static_assert(sizeof(BakeInstance) == 144, "BakeInstance stride");
_Static_assert(sizeof(BakeMaterial) == 64, "BakeMaterial stride");
_Static_assert(sizeof(BakeLight) == 112, "BakeLight stride");
_Static_assert(sizeof(BakeLightRegion) == 48, "BakeLightRegion stride");
_Static_assert(sizeof(BakeLightNode) == 80, "BakeLightNode stride");
_Static_assert(sizeof(BakeEmitter) == 16, "BakeEmitter stride");
_Static_assert(sizeof(BakeEmissiveTri) == 16, "BakeEmissiveTri stride");
_Static_assert(sizeof(BakeEmissiveNode) == 32, "BakeEmissiveNode stride");
_Static_assert(sizeof(BakeEmissiveCluster) == 32, "BakeEmissiveCluster stride");
_Static_assert(sizeof(BakeTexel) == 48, "BakeTexel stride");
_Static_assert(sizeof(BakePointSample) == 32, "BakePointSample stride");
_Static_assert(sizeof(BakeAccum) == 144, "BakeAccum stride");
_Static_assert(sizeof(BakeDirectAccum) == 120, "BakeDirectAccum stride");
_Static_assert(sizeof(BakeVolumeProbe) == 16, "BakeVolumeProbe stride");
_Static_assert(sizeof(BakeTileConstants) == 32, "BakeTileConstants stride");

#endif
