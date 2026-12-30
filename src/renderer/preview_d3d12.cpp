// The D3D12 preview renderer: the only file in this module that names a graphics API.
//
// ★★ THE FRAME BUDGET, STATED BEFORE THE CODE AND MEASURED AFTER IT.
//
//    Interactive viewport, 1600x900, `mpl_combat_dyson` (2,692 actors — SR-SCALE-MAX):
//      total frame       <= 16.6 ms   (60 Hz; the old editor died at 1-2 SECOND frames)
//      renderer CPU      <=  4.0 ms   on the UI thread, so the shell keeps 12 ms of its own
//      renderer GPU      <=  8.0 ms   leaving half the GPU frame for the seven empty stages
//      scene build       <= 50.0 ms   once per DOCUMENT REVISION, never per frame
//    `tests/preview_main.cpp` measures all four and prints them against these numbers.
//
//    The design that meets it, rather than a pass that optimises towards it afterwards:
//    ONE instanced draw for every actor marker in the level, per pass; per-instance data in a
//    DEFAULT-heap structured buffer uploaded once per revision; persistent targets and pipeline
//    states; two frames in flight with a bounded fence wait; per-stage GPU timestamps so a
//    regression has an address instead of a feeling.

#include <echo/codecs/bc_decode.hpp>
#include <echo/codecs/placement_model.hpp>
#include <echo/renderer/bind_ranges.hpp>
#include <echo/renderer/d3d12_select.hpp>
#include <echo/renderer/layer_edges.hpp>
#include <echo/renderer/preview.hpp>
#include <echo/foundation/gpu_guard.hpp>
#include <echo/renderer/runtime_lights.hpp>
#include <echo/bakes/bake_inputs.hpp>

#include "internal/bake_routes.hpp"
#include "internal/cascade_fit.hpp"
#include "internal/d3d12_util.hpp"
#include "internal/collision_pass.hpp"
#include "internal/gizmo_wire_pass.hpp"
#include "internal/volumelight_pass.hpp"
#include "preview_hooks.hpp"
#include "internal/pipeline_compiler.hpp"
#include "internal/texture_placement.hpp"
#include <echo/renderer/render_target_view.hpp>

#include <algorithm>
#include <atomic>
#include <cfloat>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <optional>
#include <thread>
#include <unordered_map>
#include <span>
#include <unordered_set>
#include <vector>

#include <echo/renderer/texture_residency.hpp>
#include "internal/texture_streamer.hpp"

namespace echo::render {
struct PreparedLightmaps {
    LightmapScene            lightmaps;
    Status                   status;
    bool                     upload_failed{};   // the level then draws without baked lighting, as a failed upload always has
    dx::Tracked              gi, dir_occ, pun_occ, ao0, ao1, probe_cubes, volume_rows;
    std::vector<dx::Tracked> volume_textures;
    LightmapScene            level_arrays;   // the scene's GI arrays with their texels, kept for its layers' (apply_layer_gi)
};
}  // namespace echo::render

namespace {

// dxc -T {vs,ps}_6_0 -Zpr, run at build time by CMakeLists.txt. The renderer consumes SHADER
// BYTECODE BLOBS and never a source string.
//
// ★★ THIS IS THE SEAM THAT MATTERS. `05` §1 puts the game's OWN compiled DXIL in these pipelines.
//    So the pipeline path takes opaque bytecode from the start and our shaders are compiled ahead
//    of time to the same container the game ships — not compiled from HLSL at runtime, which would
//    make swapping in the game's bytecode a restructure instead of a substitution. The Windows SDK
//    ships both dxc.exe and dxil.dll, so the output is validator-signed and needs no developer mode.
#include "scene_vs.h"
#include "scene_generic_ps.h"
#include "scene_depth_clip_ps.h"
#include "scene_validation_colour_ps.h"
#include "scene_validation_colour_dual_ps.h"
#include "scene_generic_dual_source_ps.h"
#include "scene_program_chunks.h"
#include "scene_draw_id_ps.h"
#include "scene_draw_id_translucent_ps.h"
#include "overlay_vs.h"
#include "overlay_ps.h"
#include "resolve_vs.h"
#include "resolve_ps.h"
#include "cascade_moments_cs.h"
#include "cascade_blur_cs.h"
#include "bloom_threshold_ps.h"
#include "bloom_resample_ps.h"
#include "bloom_blur_ps.h"
#include "bloom_kawase_ps.h"

using namespace echo;
using namespace echo::render;
using namespace echo::render::dx;

constexpr DXGI_FORMAT kHdrFormat = DXGI_FORMAT_R16G16B16A16_FLOAT;   // `05` §3
constexpr UINT        kHdrBytesPerPixel = 8;

// IEEE-754 binary16 -> binary32, exact in every case. The oracle compares against the value the
// resolve's `Load` actually returned, so a fast approximate decode here would show up as chain
// error and be blamed on the shader.
f32 half_to_float(u16 h) noexcept {
    const u32 sign = static_cast<u32>(h & 0x8000u) << 16;
    const u32 exponent = (h >> 10) & 0x1Fu;
    const u32 mantissa = h & 0x3FFu;
    u32       bits;
    if (exponent == 0) {
        // Zero or subnormal. A subnormal half is exactly `mantissa * 2^-24` and binary32 holds
        // that exactly, so this is a conversion rather than a rounding.
        const f32 magnitude = static_cast<f32>(mantissa) * 5.9604644775390625e-8f;
        std::memcpy(&bits, &magnitude, sizeof bits);
        bits |= sign;
    } else if (exponent == 0x1Fu) {
        bits = sign | 0x7F800000u | (mantissa << 13);
    } else {
        bits = sign | ((exponent + 112u) << 23) | (mantissa << 13);   // 127 - 15 rebias
    }
    f32 out;
    std::memcpy(&out, &bits, sizeof out);
    return out;
}
constexpr DXGI_FORMAT kDepthFormat = DXGI_FORMAT_D32_FLOAT;
constexpr DXGI_FORMAT kDisplayFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
// The _SRGB view is where the hardware sRGB encode of stage 10 happens. The resource stays UNORM
// because a flip-model swapchain will not accept an _SRGB format directly.
constexpr DXGI_FORMAT kDisplaySrgbFormat = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;

constexpr UINT kSwapchainBuffers = 2;
constexpr UINT kMaxFramesInFlight = 3;
constexpr UINT kTimestampsPerFrame = kStageCount * 2 + 2;   // two per stage, plus whole-frame
constexpr UINT kFrameTotalBegin = kStageCount * 2;
constexpr UINT kFrameTotalEnd = kStageCount * 2 + 1;

// The background clears to exact black and the depth to the reverse-Z far value. Black is chosen
// because it is not a value: an editor background tint would be an authored magnitude in the one
// place a reader would never think to look for one. The frame is never empty regardless — the
// overlay stage always draws the floor grid, the world axes and the level bounds, and
// `tests/preview_main.cpp` asserts a non-background pixel floor so "it rendered black" cannot pass.

// The actor marker's extent in metres. It reads correctly against the one-metre floor grid, and it
// is a MARKER size -- it says "an actor is here", never how big the actor is.
constexpr f32 kActorMarkerMetres = 0.5f;

// ★ THE LOOK RIDES IN THE SAME PER-FRAME SLOT, and the layout is written out longhand rather than
//   left to HLSL packing luck: every float3 starts on a 16-byte boundary with its companion scalar
//   filling the fourth lane, which is exactly how `resolve.hlsl` declares it. 192 of the 256-byte
//   stride are used.
struct alignas(16) FrameConstants {
    f32 view_proj[16];        // 0
    f32 camera_pos[3];        // 64
    f32 pad0;                 // 76
    f32 look_enabled;         // 80 — 0 when no look is loaded, or the operator is one we refuse
    f32 exposure_ev;          // 84 — k_exposure + k_exposure_offset, BEFORE exp2
    f32 hable_a;              // 88
    f32 hable_b;              // 92
    f32 hable_c;              // 96
    f32 hable_d;              // 100
    f32 hable_denominator;    // 104 — F(W), as the engine precomputes k_hable_denominator
    f32 saturation;           // 108
    f32 saturation_levels[3]; // 112
    f32 offset_center;        // 124
    f32 screen_tint[3];       // 128 — tint * intensity, NO exposure folded in
    f32 preserve_luminance;   // 140
    f32 offset_low[3];        // 144
    f32 look_pad0;            // 156
    f32 offset_mid[3];        // 160
    f32 look_pad1;            // 172
    f32 offset_high[3];       // 176
    f32 look_pad2;            // 188
    f32 world_ambient[3];     // 192 — k_world_ambient, read by scene.hlsl only
    u32 gi_enabled;           // 204
    u32 lm_placement_count;   // 208
    u32 lm_pool_vertices;     // 212
    u32 lm_slices_per_set;    // 216
    u32 volume_count;         // 220 — 0 keeps the volume term off
    f32 world_ambient_irradiance[3];   // 224 — k_world_ambient_irradiance (perframecb @48), volumes only
    f32 ggx_irradiance_intensity;      // 236 — k_ggx_irradiance_intensity (perframecb @864)
    u32 volume_placement_count;        // 240
    u32 rt_primary_count;              // 244 - runtime_direct_term.hlsli: lights[0, this) is the primary directional
    u32 rt_light_count;                // 248
    f32 fog_density;                   // 252 - k_fog_density
    u32 rt_occlusion_bound;            // 256 - bit 0 DirOcc, bit 1 PunOcc
    u32 csm_count;                     // 260 - cascade_term.hlsli: 0 keeps the primary light's cascades off
    u32 rt_primary_slot;               // 264 - k_primary_dir_light_idx
    u32 rt_level_slots;                // 268 - the level's directional-light table, after rt_light_count lights
    f32 eye_forward[3];                // 272 - the view's unit forward (k_eye_zaxis)
    u32 game_view;                     // 284 - 1: the selection tint is left out (Game View)
    f32 csm_rows[3][4];                // 288 - world -> cascade-0 uvz
    f32 csm_splits[4];                 // 336
    f32 csm_offsets[4][4];             // 352
    f32 csm_scales[4][4];              // 416
    f32 world_ambient_spec[3];         // 480 - k_world_ambient_spec (perframecb @32)
    u32 probe_count;                   // 492 - 0 keeps the ambient specular off
    f32 sgopts[2];                     // 496 - k_sgopts.xy: sg_rough_cutoff, cubemap_offset
    u32 probe_placement_count;         // 504
    f32 shader_time;                   // 508 - k_time0_x, seconds; the backdrop flipbooks read it
    f32 exposure;                      // 512 - k_exposure alone: the backdrop programs divide by exp2 of it
    u32 gi_page;                       // 516 - the lightmap page gi_lightmap holds; a backdrop row naming another reads black
    u32 env_light_words;               // 520 - MeshScene::env_lighting's length; 0: no backdrop row is lit
    f32 sg_sharpness;                  // 524 - k_sgopts.z
    f32 sg_ambient_spec;               // 528 - k_sgopts.w
    u32 decal_max_per_cluster;         // 532 - k_max_decals_per_cluster; 0: no decal record is bound
    u32 decal_elem_masks_offset;       // 536 - k_decal_elem_masks_offset
    u32 decal_cluster_x;               // 540 - k_num_x_clusters
    u32 decal_cluster_xy;              // 544 - k_num_xy_clusters
    f32 decal_range[2];                // 548 - k_cluster_range_min / max
    u32 radiance_frame;                // 556 - 1: a lighting input is live, so the frame is radiance (scene.hlsl)
    f32 depth_linear_ab[2];            // 560 - k_projection_a / b: view depth = b / (scene depth - a)
    u32 material_array_base;           // 568 - descriptors from texture i's Texture2D view to its Texture2DArray view
    f32 frame_pad2;                    // 572
    FogRows fog;                       // 576 - perframecb rows 11-14 (@176, @192, @208, @224)
    u32 ball_probe;                    // 640 - CaptureOptions::ball: the probe, volume and LPIDX at its position
    u32 ball_volume;                   // 644
    u32 ball_lpidx;                    // 648
    u32 ball_pad;                      // 652
};
static_assert(sizeof(FrameConstants) == 656, "scene.hlsl declares this cbuffer field for field; resolve.hlsl a prefix");
// ThumbnailLighting::WorkLight: resolve.hlsl scales the frame by kWorkLight and applies no other part of a look. Its
// curve is a straight line with these numbers. In a radiance frame the grid and the other editor colours stay as they are.
constexpr f32 kWorkLight = 0.5f;   // a new shape's top looks nearly as light as once the lighting is finished
void use_work_light(FrameConstants& c) noexcept {
    constexpr f32 kTiny = 1e-6f, kResolveHableF = 0.3f;
    c.radiance_frame = 1;
    c.look_enabled = 1.f;
    c.exposure_ev = std::log2(kWorkLight);
    c.hable_a = 0.f;
    c.hable_b = kTiny;
    c.hable_c = 1.f / kTiny;
    c.hable_d = 1.f;
    c.hable_denominator = 1.f / kResolveHableF;
    c.saturation = 1.f;
    c.offset_center = 0.5f;
    c.preserve_luminance = 0.f;
    for (f32& tint : c.screen_tint) tint = 1.f;
    for (f32* offsets : {c.offset_low, c.offset_mid, c.offset_high}) std::fill_n(offsets, 3, 0.f);
}
constexpr UINT kConstantBufferStride = (sizeof(FrameConstants) + 255) & ~255u;   // D3D12 requires 256-byte-aligned CBV offsets
// Per frame in flight: the frame's own block, then one per cascade: its caster projection as view_proj,
// and every lighting term off so an alpha-tested caster's clip pass shades nothing.
constexpr UINT kFrameConstantSlots = 1 + kMaxCascades;
constexpr UINT64 frame_constants_offset(UINT frame, UINT slot) noexcept {
    return (static_cast<UINT64>(frame) * kFrameConstantSlots + slot) * kConstantBufferStride;
}

struct MeshVertex {
    f32 pos[3];
    f32 normal[3];
    f32 uv[2];
    u32 colour{0xFFFFFFFFu};
    f32 tangent[4]{};
    u32 colour1{0xFFFFFFFFu};
    f32 uv1[2]{};
};
static_assert(sizeof(MeshVertex) == sizeof(MeshVertexPNT),
              "the marker cube and real geometry share one input layout and one vertex shader");

// The shader-visible SRV heap's fixed slots. Everything after them is one base-colour texture each.
constexpr UINT kSrvHdrSource = 0;
constexpr UINT kSrvDefaultTexture = 1;
constexpr UINT kSrvLightmapGi = 2;
constexpr UINT kSrvDirOcc = 3;         // the lightmap table's second range: t10, t11
constexpr UINT kSrvPunOcc = 4;
constexpr UINT kSrvAo0 = 5;            // the table's third range: t17, t18
constexpr UINT kSrvAo1 = 6;
constexpr UINT kSrvVolumeFirst = 7;   // kMaxPreviewVolumes x k_irradiance_0..3, volume-major, then the shadow atlas
constexpr UINT kSrvVolumeIrradiance = kMaxPreviewVolumes * kVolumeTexturesPerVolume;
constexpr UINT kSrvVolumeCount = kSrvVolumeIrradiance + 1;
constexpr UINT kVolumeRowBytes = sizeof(VolumeMatrix) + 16;   // k_irradiance_transform, then the shadow box
constexpr UINT kSrvCascadeMoments = kSrvVolumeFirst + kSrvVolumeCount;   // t12: every cascade's moments
constexpr UINT kSrvCascadeDepth = kSrvCascadeMoments + 1;       // the caster depth, 4x MSAA
constexpr UINT kSrvCascadeScratch = kSrvCascadeDepth + 1;       // 2: the blur's ping-pong pair
constexpr UINT kUavCascadeMoments = kSrvCascadeScratch + 2;
constexpr UINT kUavCascadeScratch = kUavCascadeMoments + 1;     // 2
constexpr UINT kSrvProbeCubes = kUavCascadeScratch + 2;       // t13: the reflection probes' cube array
constexpr UINT kSrvBloomHalf = kSrvProbeCubes + 1;       // k_bloom_src / k_bloom_map, S/2
constexpr UINT kSrvBloomQuarter = kSrvBloomHalf + 1;     // k_bloom_downscale, S/4
constexpr UINT kSrvBloomScratch = kSrvBloomQuarter + 1;  // the horizontal blur's output, S/4
constexpr UINT kSrvSceneDepth = kSrvBloomScratch + 1;    // t21: k_non_msaa_depth, the prepass depth's copy
constexpr UINT kSrvShaftDepth = kSrvSceneDepth + 1;     // the light shafts' k_lowres_depth: all opaque depth
constexpr UINT kSrvCaptureTargets = kSrvShaftDepth + 1;   // 6: the async capture's own HDR, bloom x3, depth x2
constexpr UINT kSrvFirstTexture = kSrvCaptureTargets + 6;
constexpr UINT kRtvBloomHalf = 2;                        // rtv_at: 0 HDR, 1 display, then the bloom targets
constexpr UINT kRtvBloomQuarter = 3;
constexpr UINT kRtvBloomScratch = 4;
constexpr UINT kRtvDrawIds = 5;
constexpr UINT kRtvCaptureFirst = 8;   // the async capture's HDR, display and bloom views, in the order above
constexpr UINT kRtvGizmoWires = 6;   // a UNORM view of whichever target the wires draw on, rewritten per frame
constexpr DXGI_FORMAT kDrawIdFormat = DXGI_FORMAT_R32G32_UINT;   // .x CapturedFrame::draw_ids, .y translucent_draw_ids
constexpr UINT64      kDrawIdBytesPerPixel = 8;

UINT64 draw_id_row_pitch(u32 width) {
    return (static_cast<UINT64>(width) * kDrawIdBytesPerPixel + 255) & ~UINT64{255};
}
constexpr DXGI_FORMAT kBloomFormat = DXGI_FORMAT_R11G11B10_FLOAT;   // enum 47 on every engine bloom target
constexpr UINT kBloomKernelTaps = 17;
constexpr UINT kBloomMaxIterations = 8;                  // stock levels carry 2 or 4
// The low-quality chain's five "Bloom Blur Pass" offsets, as RenderBloom's initialiser sets them.
constexpr f32  kKawasePassOffsets[] = {0.f, 1.f, 2.f, 2.f, 3.f};
constexpr f32  kBloomMagnitudeFloor = 1.1920929e-7f;     // the tonemap's own gate, 2^-23

// The root constants bloom.hlsl declares as `Bloom`.
struct BloomConstants {
    f32 weights[20]{};
    i32 axis[2]{};
    f32 source_scale{};
    f32 kawase_offset{};
};

// gaussianblur's kernel as RenderBloom builds it: exp(-k^2 / 2 sigma^2) for k = -8..8,
// normalised to sum 1. A non-positive sigma leaves the centre tap alone.
BloomConstants bloom_blur_constants(f32 sigma, i32 axis_x, i32 axis_y) {
    BloomConstants c;
    c.axis[0] = axis_x;
    c.axis[1] = axis_y;
    if (!(sigma > 0.f)) {
        c.weights[kBloomKernelTaps / 2] = 1.f;
        return c;
    }
    f32 sum = 0.f;
    for (UINT k = 0; k < kBloomKernelTaps; ++k) {
        const f32 x = static_cast<f32>(k) - static_cast<f32>(kBloomKernelTaps / 2);
        c.weights[k] = std::exp(-x * x / (2.f * sigma * sigma));
        sum += c.weights[k];
    }
    for (UINT k = 0; k < kBloomKernelTaps; ++k) c.weights[k] /= sum;
    return c;
}
constexpr DXGI_FORMAT kCascadeMomentFormat = DXGI_FORMAT_R16G16B16A16_UNORM;   // INFERRED (csm_spec.md B)
constexpr UINT kCascadeMsaa = 4;                                // shadowmsaa default
// Placement rows, row records, UV pool (PF3), then the per-placement volume index (BK13b).
constexpr u32  kLightmapBuffers = 6;
constexpr u32  kVolumeBuffer = 3;
constexpr u32  kProbeBuffer = 4;      // per placement: its reflection probe (t15)
constexpr u32  kProbeBoxBuffer = 5;   // per probe: the 32-B box record (t14)

// Upload staging is flushed at this size rather than allocated for the whole level at once: a level
// whose streamed base colours come to 100 MB should not need a 100 MB upload heap alongside the
// 100 MB of GPU textures. Large enough that the biggest single texture in the corpus (a 4096x4096
// BC7 chain) fits in one flush.
constexpr UINT64 kTextureUploadChunk = 64ull * 1024 * 1024;

// codecs::TextureResource::kMaxMips. A 16-level chain addresses 32768 texels, which is four
// doublings past the largest surface the corpus ships.
constexpr UINT kMaxTextureMips = 16;

struct LineVertex {
    f32 pos[3];
    u32 rgba;
};
static_assert(sizeof(LineVertex) == sizeof(FaceOverlayVertex), "face mode draws through the overlay's input layout");
constexpr INT kFaceDepthBias = 64;
constexpr f32 kFaceSlopeBias = 1.f;

// ── Editor chrome. Overlay-only: grid, axes, bounds, selection. No shading path reads these. ─────
constexpr u32 kGridMinor = 0xFF1C1C1Cu;   // 0xAABBGGRR
constexpr u32 kGridMajor = 0xFF383838u;
constexpr u32 kBoundsWire = 0xFF9090C8u;
constexpr u32 kSelectionWire = 0xFF20E0FFu;
constexpr u32 kReflectionProbeWire = 0xFFE0C040u;
constexpr u32 kLightingVolumeWire = 0xFF60C060u;
constexpr f32 kProbeCrossMetres = 0.6f;
constexpr u32 kAxisX = 0xFF3030E0u;
constexpr u32 kAxisY = 0xFF30E030u;
constexpr u32 kAxisZ = 0xFFE07030u;

// The actor MARKER: a half-metre cube centred on the origin, with per-face normals so the faces
// shade independently. Its size lives HERE, in its vertices, and not in the instance matrix -- the
// matrix is the placement's real world transform and is shared with real mesh geometry.
// Wound clockwise when seen from outside, which is D3D12's default front face.
// The source rows are tightly packed (a BC block row, or one texel row); the destination rows are
// padded to D3D12's 256-byte pitch. Copying a whole level in one memcpy would be right only when the
// two happen to agree.
// A material texture's GPU shape: a Texture2D, or a Texture2DArray when it has slices.
bool material_texture_shape_ok(const TextureUpload& upload) {
    const u32 mips = upload.mip_count();
    return mips > 0 && mips <= kMaxTextureMips && upload.slices > 0
           && upload.slices <= D3D12_REQ_TEXTURE2D_ARRAY_AXIS_DIMENSION && upload.levels.size() == u64{mips} * upload.slices;
}

D3D12_RESOURCE_DESC material_texture_desc(const TextureUpload& upload) {
    D3D12_RESOURCE_DESC desc = texture2d_desc(static_cast<DXGI_FORMAT>(upload.dxgi_format), upload.width, upload.height,
                                              D3D12_RESOURCE_FLAG_NONE);
    desc.MipLevels = static_cast<UINT16>(upload.mip_count());
    desc.DepthOrArraySize = static_cast<UINT16>(upload.slices);
    return desc;
}

void copy_texture_levels(ID3D12GraphicsCommandList* list, ID3D12Resource* texture, const TextureUpload& upload,
                         const D3D12_PLACED_SUBRESOURCE_FOOTPRINT* footprints, const UINT* row_counts,
                         const UINT64* row_bytes, UINT mips, u8* staging_cpu, ID3D12Resource* staging) {
    for (UINT level = 0; level < mips; ++level) {
        const TextureLevelSpan& span = upload.levels[level];
        const D3D12_PLACED_SUBRESOURCE_FOOTPRINT& fp = footprints[level];
        for (UINT row = 0; row < row_counts[level]; ++row) {
            std::memcpy(staging_cpu + fp.Offset + static_cast<UINT64>(row) * fp.Footprint.RowPitch,
                        upload.texels.data() + span.offset + static_cast<UINT64>(row) * row_bytes[level],
                        static_cast<std::size_t>(row_bytes[level]));
        }
        D3D12_TEXTURE_COPY_LOCATION dst{};
        dst.pResource = texture;
        dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        dst.SubresourceIndex = level;
        D3D12_TEXTURE_COPY_LOCATION src{};
        src.pResource = staging;
        src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        src.PlacedFootprint = fp;
        list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    }
}

void build_cube(std::vector<MeshVertex>& vertices, std::vector<u16>& indices) {
    struct Face {
        f32 normal[3];
        f32 origin[3];
        f32 du[3];
        f32 dv[3];
    };
    const Face faces[6] = {
        {{0, 0, -1}, {-1, -1, -1}, {2, 0, 0}, {0, 2, 0}},
        {{0, 0, +1}, {+1, -1, +1}, {-2, 0, 0}, {0, 2, 0}},
        {{-1, 0, 0}, {-1, -1, +1}, {0, 0, -2}, {0, 2, 0}},
        {{+1, 0, 0}, {+1, -1, -1}, {0, 0, 2}, {0, 2, 0}},
        {{0, -1, 0}, {-1, -1, +1}, {2, 0, 0}, {0, 0, -2}},
        {{0, +1, 0}, {-1, +1, -1}, {2, 0, 0}, {0, 0, 2}},
    };
    vertices.clear();
    indices.clear();
    for (const Face& face : faces) {
        const auto base = static_cast<u16>(vertices.size());
        for (int corner = 0; corner < 4; ++corner) {
            const f32 u = (corner == 1 || corner == 2) ? 1.f : 0.f;
            const f32 v = (corner >= 2) ? 1.f : 0.f;
            MeshVertex vertex{};
            for (int axis = 0; axis < 3; ++axis) {
                vertex.pos[axis] =
                    0.5f * kActorMarkerMetres
                    * (face.origin[axis] + face.du[axis] * u + face.dv[axis] * v);
                vertex.normal[axis] = face.normal[axis];
            }
            // Present so the marker matches the one input layout the whole scene pass uses. A
            // marker is never textured -- it draws with ShadeMode::Flat -- so these are unread.
            vertex.uv[0] = u;
            vertex.uv[1] = v;
            vertices.push_back(vertex);
        }
        // ★ FRONT-FACING IN SCREEN SPACE: counter-clockwise under the right-handed view, which is
        //   what raster_state declares front (it was clockwise under the pre-PF1 mirrored basis;
        //   the reflection flips both together). The first version of this wound the other way, so
        //   CULL_MODE_BACK kept the INTERIOR faces of every marker; their normals point away from
        //   the camera, N.V clamps to zero and the whole level rendered as black specks on the
        //   floor grid. It passed every check that existed at the time, because the mirror control
        //   drew its marker with kInstanceSelected -- which forces shade to 1 and walks straight
        //   past the shading path. `tests/preview_main.cpp` now renders an UNSELECTED marker and
        //   requires it to be bright, which is the check that can see this.
        const u16 order[6] = {0, 2, 1, 0, 3, 2};
        for (u16 offset : order) indices.push_back(static_cast<u16>(base + offset));
    }
}

void push_line(std::vector<LineVertex>& out, Vec3 a, Vec3 b, u32 rgba) {
    out.push_back({{a.x, a.y, a.z}, rgba});
    out.push_back({{b.x, b.y, b.z}, rgba});
}

void push_box(std::vector<LineVertex>& out, const Aabb& box, u32 rgba) {
    const f32 x[2] = {box.lo.x, box.hi.x};
    const f32 y[2] = {box.lo.y, box.hi.y};
    const f32 z[2] = {box.lo.z, box.hi.z};
    for (int i = 0; i < 2; ++i) {
        for (int j = 0; j < 2; ++j) {
            push_line(out, {x[0], y[i], z[j]}, {x[1], y[i], z[j]}, rgba);
            push_line(out, {x[i], y[0], z[j]}, {x[i], y[1], z[j]}, rgba);
            push_line(out, {x[i], y[j], z[0]}, {x[i], y[j], z[1]}, rgba);
        }
    }
}

// The floor grid is one metre where one metre is legible and decades up from there, so a 30 m arena
// and a 600 m level both get a readable ground plane. That makes the Y-up-METRES convention
// something the user can see rather than something a comment claims.
f32 grid_spacing_for(f32 extent) noexcept {
    f32 spacing = 1.f;
    while (extent / spacing > 120.f) spacing *= 10.f;
    return spacing;
}

// The world-space corners of a volume's unit cube: volume_unit() is u = A p + t, so p = A^-1 (u - t).
bool volume_corners(const VolumeMatrix& v, Vec3 (&corners)[8]) {
    const f32* m = v.m;
    const f32 a[3][3] = {{m[0], m[4], m[8]}, {m[1], m[5], m[9]}, {m[2], m[6], m[10]}};
    const f32 c00 = a[1][1] * a[2][2] - a[1][2] * a[2][1];
    const f32 c01 = a[1][2] * a[2][0] - a[1][0] * a[2][2];
    const f32 c02 = a[1][0] * a[2][1] - a[1][1] * a[2][0];
    const f32 det = a[0][0] * c00 + a[0][1] * c01 + a[0][2] * c02;
    if (std::abs(det) < 1e-12f) return false;
    const f32 inv[3][3] = {
        {c00 / det, (a[0][2] * a[2][1] - a[0][1] * a[2][2]) / det, (a[0][1] * a[1][2] - a[0][2] * a[1][1]) / det},
        {c01 / det, (a[0][0] * a[2][2] - a[0][2] * a[2][0]) / det, (a[0][2] * a[1][0] - a[0][0] * a[1][2]) / det},
        {c02 / det, (a[0][1] * a[2][0] - a[0][0] * a[2][1]) / det, (a[0][0] * a[1][1] - a[0][1] * a[1][0]) / det}};
    for (int i = 0; i < 8; ++i) {
        const f32 u[3] = {((i & 1) ? 1.f : -1.f) - m[12], ((i & 2) ? 1.f : -1.f) - m[13], ((i & 4) ? 1.f : -1.f) - m[14]};
        corners[i] = Vec3{inv[0][0] * u[0] + inv[0][1] * u[1] + inv[0][2] * u[2],
                          inv[1][0] * u[0] + inv[1][1] * u[1] + inv[1][2] * u[2],
                          inv[2][0] * u[0] + inv[2][1] * u[1] + inv[2][2] * u[2]};
    }
    return true;
}

constexpr int kBoxEdges[12][2] = {{0, 1}, {2, 3}, {4, 5}, {6, 7}, {0, 2}, {1, 3},
                                  {4, 6}, {5, 7}, {0, 4}, {1, 5}, {2, 6}, {3, 7}};

// The selected marker's wire box, drawn whichever layers are on: the selection stays visible.
void select_wire(std::vector<LineVertex>& out, const SceneData& scene) {
    for (const GpuInstance& inst : scene.instances) {
        if ((inst.flags & kInstanceSelected) == 0u) continue;
        // The marker's own eight corners, so the highlight sits on the box rather than near it.
        const Vec3 centre{inst.world[3], inst.world[7], inst.world[11]};
        Vec3       corners[8];
        for (int i = 0; i < 8; ++i) {
            const f32 h = 0.5f * kActorMarkerMetres;
            const f32 local[3] = {(i & 1) ? h : -h, (i & 2) ? h : -h, (i & 4) ? h : -h};
            corners[i] = Vec3{centre.x + inst.world[0] * local[0] + inst.world[1] * local[1] + inst.world[2] * local[2],
                              centre.y + inst.world[4] * local[0] + inst.world[5] * local[1] + inst.world[6] * local[2],
                              centre.z + inst.world[8] * local[0] + inst.world[9] * local[1] + inst.world[10] * local[2]};
        }
        for (const auto& edge : kBoxEdges) push_line(out, corners[edge[0]], corners[edge[1]], kSelectionWire);
        break;
    }
}

void build_overlay(std::vector<LineVertex>& out, const SceneData& scene, u32 layers,
                   std::span<const codecs::ProbePoint> probe_points, std::span<const VolumeCandidate> volumes, f32 grid_height) {
    out.clear();
    if ((layers & kViewBounds) != 0) push_box(out, scene.bounds, kBoundsWire);
    if ((layers & kViewReflectionProbes) != 0) {
        const f32 h = 0.5f * kProbeCrossMetres;
        for (const codecs::ProbePoint& probe : probe_points) {
            const Vec3 c = probe.position;
            push_line(out, {c.x - h, c.y, c.z}, {c.x + h, c.y, c.z}, kReflectionProbeWire);
            push_line(out, {c.x, c.y - h, c.z}, {c.x, c.y + h, c.z}, kReflectionProbeWire);
            push_line(out, {c.x, c.y, c.z - h}, {c.x, c.y, c.z + h}, kReflectionProbeWire);
        }
    }
    if ((layers & kViewLightingVolumes) != 0) {
        for (const VolumeCandidate& volume : volumes) {
            Vec3 corners[8];
            if (!volume_corners(volume.to_unit, corners)) continue;
            for (const auto& edge : kBoxEdges) push_line(out, corners[edge[0]], corners[edge[1]], kLightingVolumeWire);
        }
    }
    select_wire(out, scene);
    if ((layers & kViewMarkers) == 0 || (layers & kViewNoGrid) != 0) return;

    // The GRID follows `focus`, because a floor that stretches to the furthest stray actor is a
    // floor you cannot read. The BOUNDS WIRE below is drawn from the true extent, so the strays
    // remain visible and nothing is quietly cropped out of the picture.
    const Aabb& bounds = scene.focus;
    const f32   span_x = bounds.hi.x - bounds.lo.x;
    const f32   span_z = bounds.hi.z - bounds.lo.z;
    const f32   spacing = grid_spacing_for(std::max(span_x, span_z));

    // Stepped by INTEGER index off a snapped origin. Accumulating a float in the loop drifts, and
    // the drift lands in `major`, which would make every tenth line flicker between shades.
    const auto cell_lo = [&](f32 v) { return static_cast<long>(std::floor(v / spacing)); };
    const auto cell_hi = [&](f32 v) { return static_cast<long>(std::ceil(v / spacing)); };
    const long x0 = cell_lo(bounds.lo.x);
    const long x1 = cell_hi(bounds.hi.x);
    const long z0 = cell_lo(bounds.lo.z);
    const long z1 = cell_hi(bounds.hi.z);

    const auto line_colour = [](long cell) { return (cell % 10) == 0 ? kGridMajor : kGridMinor; };
    for (long i = x0; i <= x1; ++i) {
        const f32 x = static_cast<f32>(i) * spacing;
        push_line(out, {x, grid_height, static_cast<f32>(z0) * spacing},
                  {x, grid_height, static_cast<f32>(z1) * spacing}, line_colour(i));
    }
    for (long i = z0; i <= z1; ++i) {
        const f32 z = static_cast<f32>(i) * spacing;
        push_line(out, {static_cast<f32>(x0) * spacing, grid_height, z},
                  {static_cast<f32>(x1) * spacing, grid_height, z}, line_colour(i));
    }

    // World axes at the origin, sized from the grid so they read at any level scale, then clamped
    // to the level's own smallest half-extent so the Y axis does not shoot out of the top of the
    // frame on a level that is long and flat -- which every arena is.
    // Red/green/blue for X/Y/Z is the convention other 3D editors show.
    const f32 span_y = bounds.hi.y - bounds.lo.y;
    const f32 half_min = 0.5f * std::min(std::min(span_x, span_y), span_z);
    const f32 axis = std::min(spacing * 5.f, std::max(half_min, spacing));
    const Vec3 origin{0.f, grid_height, 0.f};
    push_line(out, origin, {axis, grid_height, 0.f}, kAxisX);
    push_line(out, origin, {0.f, grid_height + axis, 0.f}, kAxisY);
    push_line(out, origin, {0.f, grid_height, axis}, kAxisZ);
}

D3D12_DEPTH_STENCIL_DESC depth_state(bool write, D3D12_COMPARISON_FUNC func) noexcept {
    D3D12_DEPTH_STENCIL_DESC desc{};
    desc.DepthEnable = TRUE;
    desc.DepthWriteMask = write ? D3D12_DEPTH_WRITE_MASK_ALL : D3D12_DEPTH_WRITE_MASK_ZERO;
    desc.DepthFunc = func;
    return desc;
}

D3D12_RASTERIZER_DESC raster_state(D3D12_CULL_MODE cull) noexcept {
    D3D12_RASTERIZER_DESC desc{};
    desc.FillMode = D3D12_FILL_MODE_SOLID;
    desc.CullMode = cull;
    desc.FrontCounterClockwise = TRUE;   // the right-handed view flips screen winding (camera.hpp)
    desc.DepthClipEnable = TRUE;
    return desc;
}

D3D12_BLEND_DESC blend_state(bool alpha) noexcept {
    D3D12_BLEND_DESC desc{};
    D3D12_RENDER_TARGET_BLEND_DESC& rt = desc.RenderTarget[0];
    rt.BlendEnable = alpha ? TRUE : FALSE;
    rt.SrcBlend = D3D12_BLEND_SRC_ALPHA;
    rt.DestBlend = D3D12_BLEND_INV_SRC_ALPHA;
    rt.BlendOp = D3D12_BLEND_OP_ADD;
    rt.SrcBlendAlpha = D3D12_BLEND_ONE;
    rt.DestBlendAlpha = D3D12_BLEND_INV_SRC_ALPHA;
    rt.BlendOpAlpha = D3D12_BLEND_OP_ADD;
    rt.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    return desc;
}

// Reverse-Z (camera.hpp): the near plane is 1, the far plane 0, so the clear is 0 and every depth
// test is a GREATER. One constant decides it and every state below is derived from that constant.
constexpr FLOAT kDepthClear = kReverseZ ? 0.f : 1.f;
// The scene depth's typeless storage: a D32_FLOAT view for the depth tests, and a plain copy source for
// k_non_msaa_depth (R32_FLOAT, the same typeless group).
constexpr DXGI_FORMAT kDepthStorageFormat = DXGI_FORMAT_R32_TYPELESS;
constexpr DXGI_FORMAT kSceneDepthFormat = DXGI_FORMAT_R32_FLOAT;

constexpr D3D12_COMPARISON_FUNC kDepthWriteFunc =
    kReverseZ ? D3D12_COMPARISON_FUNC_GREATER : D3D12_COMPARISON_FUNC_LESS;
constexpr D3D12_COMPARISON_FUNC kDepthTestFunc =
    kReverseZ ? D3D12_COMPARISON_FUNC_GREATER_EQUAL : D3D12_COMPARISON_FUNC_LESS_EQUAL;
// EMaterialType 3 "Depth Fail Transparent" draws where the surface is behind what is already there.
// The driver compiles each pipeline state on one thread; a cold level queues tens of program chunks.
unsigned pipeline_workers() {
    return pipeline_compile_workers(std::thread::hardware_concurrency(), d3d12_enable_validation() && d3d12_gpu_based_validation());
}

bool program_chunks_wanted() {
    static const bool wanted = program_chunks_compile(d3d12_enable_validation() && d3d12_gpu_based_validation());
    return wanted;
}

constexpr D3D12_COMPARISON_FUNC kDepthFailFunc =
    kReverseZ ? D3D12_COMPARISON_FUNC_LESS : D3D12_COMPARISON_FUNC_GREATER;

// The engine's render buckets that the preview's meshes fall in, in the order of its bucket-name
// table (21 entries): Skirts, Forward Opaques, Opaque Alpha-Tested,
// Transparents, Depth Fail Transparents, LowRes Transparents, Refraction, Skydome, Transparents
// (Post AA). Skydome moves ahead of the transparents here: nothing in this frame writes depth where
// the sky is, so drawn after them it would paint over every pane of glass it is seen through.
enum class Bucket : u8 { Skirt, Opaque, AlphaTested, Skydome, Transparent, DepthFail, LowRes, Refraction, PostAA };

Bucket bucket_of(const BatchPass& pass) noexcept {
    switch (pass.material_type) {
        case 3: return Bucket::DepthFail;
        case 4: return Bucket::LowRes;
        case 11: return Bucket::Skirt;
        case 12: return Bucket::Refraction;
        case 14: return Bucket::Skydome;
        case 15: return Bucket::PostAA;
        default: break;
    }
    if (codecs::material_type_is_transparent(pass.material_type)) return Bucket::Transparent;   // 2, 5
    const std::optional<codecs::EngineBlendState> blend = codecs::engine_blend_state(pass.blend_mode);
    if (pass.material_type == 10 || (blend && blend->alpha_to_coverage)) return Bucket::AlphaTested;
    return Bucket::Opaque;
}

// IsPrepassMaterialType, widened to every non-transparent type the preview has always drawn opaque.
bool writes_prepass_depth(u16 material_type) noexcept {
    return !codecs::material_type_is_transparent(material_type) || codecs::material_type_is_prepass(material_type);
}

// A batch leaves the batched opaque draws when it blends: every transparent type, and an opaque
// type whose blend mode still turns blending on.
bool draws_blended(const BatchPass& pass) noexcept {
    if (codecs::material_type_is_transparent(pass.material_type)) return true;
    const std::optional<codecs::EngineBlendState> blend = codecs::engine_blend_state(pass.blend_mode);
    return blend && blend->enable;
}

D3D12_RENDER_TARGET_BLEND_DESC engine_blend_desc(const codecs::EngineBlendState& s) noexcept {
    D3D12_RENDER_TARGET_BLEND_DESC rt{};
    rt.BlendEnable = s.enable ? TRUE : FALSE;
    rt.SrcBlend = static_cast<D3D12_BLEND>(s.src + 1);
    rt.DestBlend = static_cast<D3D12_BLEND>(s.dst + 1);
    rt.BlendOp = static_cast<D3D12_BLEND_OP>(s.op + 1);
    rt.SrcBlendAlpha = static_cast<D3D12_BLEND>(s.src_alpha + 1);
    rt.DestBlendAlpha = static_cast<D3D12_BLEND>(s.dst_alpha + 1);
    rt.BlendOpAlpha = static_cast<D3D12_BLEND_OP>(s.op_alpha + 1);
    rt.LogicOp = D3D12_LOGIC_OP_NOOP;
    rt.RenderTargetWriteMask = s.write_mask;
    return rt;
}

// The batch constants after the law: what shade_forward reads for a blended draw.
struct BlendConstants {
    f32 transmittance[3];
    f32 fresnel_factor;
    f32 opacity;
    f32 sqrt_roughness;   // < 0: the material has no specular layer
    f32 metallic;
    u32 pass_index;       // the batch's MaterialPassGpu row; kNoPassMap: none
};

// One row per batch of the material-pass buffer (t16), scene.hlsl's MaterialPass: the maps index the
// unbounded texture table (t0 space9), which starts at the first material texture.
struct MaterialPassGpu {
    u32 maps[kPassMapCount];
    u32 bits;
    f32 tint_offset;         // layer0.specular.basecolortintoffset
    f32 diffuse_intensity;   // layer0.specular.diffuseintensity
    f32 rim0_radiance[3];
    f32 rim0_falloff;
    f32 rim1_radiance[3];
    f32 rim1_falloff;
    f32 normal_intensity;
    f32 weight_scale;
    f32 weight_offset;
    f32 blend_fade;
    f32 height_scale;
    f32 height_offset;
    f32 emissive_blend;
    f32 weight_scale2;       // layer2.layerblend, as layer1's above
    f32 weight_offset2;
    f32 blend_fade2;
    f32 height_scale2;
    f32 height_offset2;
    f32 emissive_blend2;
    struct Glow {
        u32 bits;             // kGlow*
        f32 radiance[3];      // tint x intensity x emissivescale
        f32 falloff;
        f32 uv[4];            // uscale, vscale, uoffset, voffset
        f32 uv2[4];
        f32 flow_phase, flow_scale;
        f32 near_start, near_end;
    } glow[2];
    struct Backdrop {         // backdrop_shaders.hpp, read only under kPassBackdrop
        f32 rate, phase, frames;
        u32 pingpong;
        f32 grid[2], scroll[2];
        f32 offset_u, offset_t;
        u32 weights;
        f32 noise_uv, noise_scale, noise_offset;
        f32 colour[3];
        u32 clamp_rgb;
        f32 pad[2];
    } backdrop;
    struct Fx {               // fx_shaders.hpp, read only under kPassFx
        u32 flow;
        f32 radiance[3];
        f32 opacity, scroll_speed;
        f32 scroll[2];
        f32 uv[4], base_uv[4];
        f32 base_scroll[2];
        f32 base_scroll_speed, flow_scroll_speed;
        f32 flow_uv[4];
        f32 flow_speed, flow_offset, flow_scale, weight_scale;
        f32 weight_offset, blend_fade, emissive_factor, opacity_factor;
    } fx;
    struct EmissiveLayer {    // BatchPass::EmissiveLayerUv, layers 1-3
        f32 uv[4];
        f32 scroll_speed;
        f32 flow_uv[4];
        f32 flow_scroll_speed, flow_offset;
    } emissive_layers[3], layer0_emissive;
    u32 program;              // backdrop_programs_dispatch.hlsli's id under kPassProgram, shader_programs_dispatch.hlsli's under kPassShaderProgram
    u32 param_base;           // its matparamcb dwords: byte offset in the frame's slice of the pass buffer
    u32 param_count;
    f32 layer0_uv[4];         // BatchPass::layer0_uv: uscale, vscale, uoffset, voffset
    f32 layer0_scroll_speed;
};
static_assert(sizeof(MaterialPassGpu) == 804 && kPassMapCount == 39, "scene.hlsl's MaterialPass, MATERIAL_PASS_BYTES");
constexpr u32 kPassRim0Invert = 1u, kPassRim1Invert = 2u, kPassHeightInvert = 4u, kPassSpecularLaw = 8u,
              kPassHeightInvert2 = 16u, kPassGlowOnly = 32u, kPassBackdrop = 64u, kPassFx = 128u,
              kPassLitBackdrop = 256u, kPassProgram = 512u, kPassShaderProgram = 1024u, kPassUnitTarget1 = 2048u,
              kPassComputedTarget1 = 4096u, kPassStockTransmittance = 8192u, kPassNoLiveLights = 16384u,
              kPassNoBakedGi = 32768u;
constexpr u32 kPassLayerEdgeShift = 26u;   // 2 bits per layer: its LayerEdge
constexpr u32 kGlowInvert = 1u, kGlowNearFade = 2u;

// ECHO_SP_GENERIC_TARGET1 (probe_capture's and material_law's blend-12 must-fails): set, a shader program or a
// blend-12 batch without transmittance writes the generic glass transmittance to SV_Target1 instead of its stock
// (1, 1, 1, 1), which erases what is behind cargobay's and dyson's glass.
bool generic_program_target1() {
    static const bool value = [] {
        char*       env = nullptr;
        std::size_t size = 0;
        if (_dupenv_s(&env, &size, "ECHO_SP_GENERIC_TARGET1") != 0 || env == nullptr) return false;
        std::free(env);
        return true;
    }();
    return value;
}

// ECHO_IGNORE_STOCK_TRANSMITTANCE (probe_capture's --ignore-stock-transmittance A/B arm): set, the stock-transmittance glass draws with
// the unit Target1 of the other generic blend-12 glass, so the light behind dyson's roof and dome passes untouched.
bool ignore_stock_transmittance() {
    static const bool value = [] {
        char*       env = nullptr;
        std::size_t size = 0;
        if (_dupenv_s(&env, &size, "ECHO_IGNORE_STOCK_TRANSMITTANCE") != 0 || env == nullptr) return false;
        std::free(env);
        return true;
    }();
    return value;
}

// ECHO_PROBE_GLASS_TRANSMITS (probe_capture_dyson_glass_transmits, a must-fail): set, a probe face draws the
// stock-transmittance glass with its runtime transmittance, as the viewport does.
bool probe_glass_transmits() {
    static const bool value = [] {
        char*       env = nullptr;
        std::size_t size = 0;
        if (_dupenv_s(&env, &size, "ECHO_PROBE_GLASS_TRANSMITS") != 0 || env == nullptr) return false;
        std::free(env);
        return true;
    }();
    return value;
}

// The game's offline probe bake has dyson's roof glass block what is behind it, although its runtime PS lets most
// of it through (DYSONPORT2). A probe face draws that glass with the generic shading and
// transmittance (0), whichever way the viewport shades it. Keyed by its (shaderset, element): the ported glass
// programs (21883666c) draw the same batches.
bool probe_occluder(const BatchPass& pass, bool probe_face) {
    return probe_face && pass.blend_mode == 12 && !probe_glass_transmits()
           && echo::render::stock_transmittance(pass.key_set, pass.key_element) != nullptr;
}

// params collects the rows' matparamcb dwords; params_offset is where the slice holds params[0].
MaterialPassGpu material_pass_gpu(const BatchPass& pass, bool rim_lighting, bool specular_map, bool probe_face,
                                  std::vector<f32>& params, u32 params_offset) {
    MaterialPassGpu g{};
    const auto bind_params = [&](const std::vector<f32>& values) {
        const ProgramParamRange range = append_program_params(values, params);
        g.param_base = params_offset + range.first * 4u;
        g.param_count = range.count;
    };
    const bool occluder = probe_occluder(pass, probe_face);
    std::copy(pass.maps.begin(), pass.maps.end(), g.maps);
    if (!rim_lighting) g.maps[kPassMapRim0] = g.maps[kPassMapRim1] = kNoPassMap;
    g.bits = (pass.rim.invert ? kPassRim0Invert : 0u) | (pass.rim1.invert ? kPassRim1Invert : 0u)
             | (pass.layer1_blend.invert_height ? kPassHeightInvert : 0u)
             | (pass.layer2_blend.invert_height ? kPassHeightInvert2 : 0u)
             | (specular_map && pass.specular.has_specular ? kPassSpecularLaw : 0u)
             | (pass.no_live_lights ? kPassNoLiveLights : 0u) | (pass.no_baked_gi ? kPassNoBakedGi : 0u);
    g.tint_offset = pass.specular.tint_offset;
    g.diffuse_intensity = pass.specular.diffuse_intensity;
    g.rim0_radiance[0] = pass.rim.radiance.x, g.rim0_radiance[1] = pass.rim.radiance.y, g.rim0_radiance[2] = pass.rim.radiance.z;
    g.rim0_falloff = pass.rim.falloff;
    g.rim1_radiance[0] = pass.rim1.radiance.x, g.rim1_radiance[1] = pass.rim1.radiance.y, g.rim1_radiance[2] = pass.rim1.radiance.z;
    g.rim1_falloff = pass.rim1.falloff;
    g.normal_intensity = pass.normal_intensity;
    const codecs::MaterialLayerBlendParams& b = pass.layer1_blend;
    g.weight_scale = b.weight_scale, g.weight_offset = b.weight_offset, g.blend_fade = b.fade;
    g.height_scale = b.height_scale, g.height_offset = b.height_offset, g.emissive_blend = b.emissive_factor;
    const codecs::MaterialLayerBlendParams& b2 = pass.layer2_blend;
    g.weight_scale2 = b2.weight_scale, g.weight_offset2 = b2.weight_offset, g.blend_fade2 = b2.fade;
    g.height_scale2 = b2.height_scale, g.height_offset2 = b2.height_offset, g.emissive_blend2 = b2.emissive_factor;
    if (rim_lighting && pass.glow_only) g.bits |= kPassGlowOnly;
    if (const BackdropShader* shader = pass.backdrop; shader != nullptr && pass.maps[kPassMapBackdropAtlas] != kNoPassMap) {
        g.bits |= kPassBackdrop;
        g.backdrop = {shader->rate, shader->phase, shader->frames, shader->pingpong ? 1u : 0u, {shader->columns, shader->rows}, {shader->scroll_u, shader->scroll_v},
                      shader->offset_is_flipbook ? 0.f : pass.backdrop_offset, shader->offset_is_flipbook ? pass.backdrop_offset : 0.f, shader->weights, shader->noise_uv, shader->noise_scale, shader->noise_offset,
                      {shader->colour[0], shader->colour[1], shader->colour[2]}, shader->clamp_rgb ? 1u : 0u, {}};
    }
    if (pass.lit_backdrop && pass.maps[kPassMapLitBase] != kNoPassMap && pass.maps[kPassMapLitFlow] != kNoPassMap
        && pass.maps[kPassMapLitMask] != kNoPassMap)
        g.bits |= kPassLitBackdrop;
    if (const BackdropProgram* program = pass.program) {
        bool loaded = true;
        for (u32 k = 0; k < program->slot_count; ++k) loaded = loaded && pass.maps[kPassMapProgram0 + k] != kNoPassMap;
        if (loaded) g.bits |= kPassProgram;
        g.program = program->id;
        bind_params(pass.program_params);
    }
    if (const ShaderProgram* program = pass.shader_program; program != nullptr && !occluder) {
        g.bits |= kPassShaderProgram;
        if (program->unit_target1 && !generic_program_target1()) g.bits |= kPassUnitTarget1;
        if (program->computed_target1 && !generic_program_target1()) g.bits |= kPassComputedTarget1;
        g.program = program->id;
        bind_params(pass.program_params);
    }
    // A blend-12 element without layer0.transmittance has no transmittance to write: 96 of the 109 such stock PSs
    // on the four combat maps store SV_Target1 = (1, 1, 1, 1) (the rest sample a map), and dyson's roof glass is one.
    const bool generic_shading = pass.backdrop == nullptr && !pass.lit_backdrop && pass.program == nullptr
                                 && (pass.shader_program == nullptr || occluder) && pass.fx == nullptr;
    // Dyson's roof and dome glass are generic batches whose stock PS tints what is behind by a map
    // (stock_transmittance.hpp): their maps sit in the program slots and the scale and power in its params.
    const bool stock_transmittance = generic_shading && pass.blend_mode == 12 && pass.stock_transmittance != nullptr
                                     && !generic_program_target1() && !ignore_stock_transmittance();
    if (occluder) {
        // no Target1 bit: the generic transmittance
    } else if (stock_transmittance) {
        g.bits |= kPassStockTransmittance;
        bind_params({pass.stock_transmittance->scale, pass.stock_transmittance->fresnel_power});
    } else if (generic_shading && pass.blend_mode == 12 && !pass.blend.has_transmittance && !generic_program_target1()) {
        g.bits |= kPassUnitTarget1;
    }
    if (const FxShader* shader = pass.fx; shader != nullptr) {
        const FxParams& f = pass.fx_params;
        g.bits |= kPassFx;
        g.fx = {shader->flow ? 1u : 0u, {f.radiance[0], f.radiance[1], f.radiance[2]}, f.opacity, f.scroll_speed,
                {shader->emissive_scroll[0], shader->emissive_scroll[1]}, {f.uv[0], f.uv[1], f.uv[2], f.uv[3]},
                {f.base_uv[0], f.base_uv[1], f.base_uv[2], f.base_uv[3]}, {shader->base_scroll[0], shader->base_scroll[1]},
                f.base_scroll_speed, f.flow_scroll_speed, {f.flow_uv[0], f.flow_uv[1], f.flow_uv[2], f.flow_uv[3]},
                f.flow_speed, f.flow_offset, f.flow_scale, f.weight_scale, f.weight_offset, f.blend_fade,
                f.emissive_factor, f.opacity_factor};
    }
    for (std::size_t l = 0; l < 2; ++l) {
        const codecs::MaterialRimLayerParams& src = pass.glow[l];
        MaterialPassGpu::Glow& dst = g.glow[l];
        dst.bits = (src.rim.invert ? kGlowInvert : 0u) | (src.near_fade ? kGlowNearFade : 0u);
        dst.radiance[0] = src.rim.radiance.x, dst.radiance[1] = src.rim.radiance.y, dst.radiance[2] = src.rim.radiance.z;
        dst.falloff = src.rim.falloff;
        dst.uv[0] = src.uv.uscale, dst.uv[1] = src.uv.vscale, dst.uv[2] = src.uv.uoffset, dst.uv[3] = src.uv.voffset;
        dst.uv2[0] = src.uv2.uscale, dst.uv2[1] = src.uv2.vscale, dst.uv2[2] = src.uv2.uoffset, dst.uv2[3] = src.uv2.voffset;
        dst.flow_phase = src.flow_phase, dst.flow_scale = src.flow_scale;
        dst.near_start = src.near_start, dst.near_end = src.near_end;
    }
    for (std::size_t k = 0; k < 4; ++k) {
        const BatchPass::EmissiveLayerUv& src = k < 3 ? pass.emissive_layers[k] : pass.layer0_emissive;
        MaterialPassGpu::EmissiveLayer& dst = k < 3 ? g.emissive_layers[k] : g.layer0_emissive;
        std::copy(src.uv.begin(), src.uv.end(), dst.uv);
        dst.scroll_speed = src.scroll_speed;
        std::copy(src.flow_uv.begin(), src.flow_uv.end(), dst.flow_uv);
        dst.flow_scroll_speed = src.flow_scroll_speed;
        dst.flow_offset = src.flow_offset;
    }
    const auto layer_maps = pass.maps.begin() + kPassMapLayer1Emissive;
    if (std::any_of(layer_maps, layer_maps + 3, [](u32 map) { return map != kNoPassMap; })) {
        const std::array<LayerEdge, 3> edges = layer_edges(pass.key_set, pass.key_element);
        for (u32 k = 0; k < 3; ++k) g.bits |= static_cast<u32>(edges[k]) << (kPassLayerEdgeShift + 2u * k);
    }
    const codecs::MaterialUvTransform& l0 = pass.layer0_uv.uv;
    g.layer0_uv[0] = l0.uscale, g.layer0_uv[1] = l0.vscale, g.layer0_uv[2] = l0.uoffset, g.layer0_uv[3] = l0.voffset;
    g.layer0_scroll_speed = pass.layer0_uv.scroll_speed;
    return g;
}
// Rows past the batches' own in each frame's material-pass slice: a canvas receiver's pass row with the canvas RT in
// place of its texture. One per distinct (batch, substitution) drawn in the frame.
constexpr std::size_t kCanvasPassRows = 256;
constexpr UINT kBatchLawOffset = 4;
constexpr UINT kBatchBlendOffset = kBatchLawOffset + sizeof(codecs::MaterialLawParams) / 4;
constexpr UINT kBatchConstants = kBatchBlendOffset + sizeof(BlendConstants) / 4;
constexpr u32  kBatchEmissiveBound = 1u, kBatchTranslucent = 2u, kBatchAlphaTest = 4u, kBatchFresnel = 8u,
               kBatchNoMaterial = 16u, kBatchEnvLit = 32u, kBatchDynamic = 64u, kBatchCanvasEmissive = 128u;

// Where a blended batch sits for back-to-front order: its index range's local AABB centre, cached
// against the range so an appended or rebuilt batch recomputes rather than reads a stale centre.
struct BatchCentre {
    u32 first_index{}, index_count{};
    i32 base_vertex{};
    f32 local[3]{};
};

using SortedDraw = BlendedDraw;

class Preview final : public PreviewRenderer {
public:
    Status init(const PreviewOptions&);

    Status     render(const RenderScene&, const Camera&, RenderTarget&) override;
    FrameStats last_frame_stats() const override;

    Status                 set_scene(SceneData) override;
    Status                 set_mesh_scene(MeshScene) override;
    const MeshScene&       mesh_scene() const noexcept override { return live_.mesh(); }
    Status                 set_material_scene(MaterialScene) override;
    const MaterialScene&   material_scene() const noexcept override { return materials_; }
    std::size_t            replace_textures(std::span<TextureUpload>) override;
    const SceneData&       scene() const noexcept override { return live_.scene(); }
    Status                 set_look(const LookConstants&) override;
    Status                 set_lightmap_scene(LightmapScene) override;
    std::shared_ptr<PreparedLightmaps> prepare_lightmap_scene(LightmapScene) override;
    Status                 install_lightmap_scene(std::shared_ptr<PreparedLightmaps>) override;
    const LightmapScene&   lightmaps() const noexcept override { return lightmaps_; }
    void                   clear_look() noexcept override { look_ = ResolvedLook{}; }
    void                   set_fog(const FogBlock& fog) noexcept override { fog_rows_ = shader_fog_rows(fog); }
    const ResolvedLook&    look() const noexcept override { return look_; }
    void                   select(std::size_t actor_index) override;

    void apply_deltas(std::span<const model::SceneDelta>, const model::Document&) override;
    void set_asset_sources(const AssetSources& sources) override { asset_sources_ = sources; }
    void set_material_law(bool on) override { material_law_ = on; }
    void set_volume_lighting(bool on) override { volume_lighting_ = on; }
    void set_ambient_specular(bool on) override { ambient_specular_ = on; }
    void set_rim_lighting(bool on) override { rim_lighting_ = on; }
    void set_specular_map(bool on) override { specular_map_ = on; }
    void set_backdrop(bool on) override { backdrop_ = on; }
    void set_hidden_backdrop(std::span<const model::BackdropPiece> pieces) override {
        if (!std::ranges::equal(pieces, hidden_backdrop_)) hidden_backdrop_.assign(pieces.begin(), pieces.end());
    }
    void set_instance_models(bool on) override { instance_models_ = on; }
    void set_unscripted_instance_models(bool on) override { unscripted_instance_models_ = on; }
    void set_bloom(bool on) override { bloom_ = on; }
    void set_shader_time(float seconds) override { shader_time_ = seconds; }
    void set_placeholder_probe(bool on) override { placeholder_probe_ = on; }
    void set_program_emissive(bool on) override { program_emissive_ = on; }
    void set_thumbnail_lighting(ThumbnailLighting lighting) override { thumbnail_lighting_ = lighting; }
    void set_blending(bool on) override { blending_ = on; }
    void set_game_view(bool on) override { game_view_ = on; }
    void set_gizmo_wires(GizmoWireList list, std::span<const GizmoWireVertex> vertices) override {
        gizmo_wires_.set_list(list, vertices);
    }
    void set_gizmo_wire_fade(f32 start_m, f32 end_m) override { gizmo_wires_.set_fade(start_m, end_m); }
    void set_volumetric_lights(std::span<const codecs::VolumetricLight> volumes) override { volume_lights_.set_volumes(volumes); }
    void set_light_shafts(bool on) override { light_shafts_ = on; }
    void set_collision_view(std::shared_ptr<const CollisionView> view) override { collision_.set_view(std::move(view)); }
    void set_dim_unselected(bool on) override { dim_unselected_ = on; }
    void set_selection_look(bool line_only, bool map_light) override {
        selection_line_only_ = line_only;
        selection_map_light_ = map_light;
    }
    void set_dim_layers(bool on) override { dim_layers_ = on; }
    void set_debug_view(DebugView view) override { debug_view_ = view; }
    void request_occlusion(std::span<const Vec3> points, u64 serial) override { occlusion_request(occlusion_probe_, points, serial); }
    OcclusionResult occlusion() const override { return occlusion_result(occlusion_probe_); }
    void set_game_ui(bool on) override;
    Status set_canvases(std::shared_ptr<const CanvasSet> set) override {
        canvas_receivers_ = set != nullptr && std::any_of(set->draws.begin(), set->draws.end(), [](const CanvasDraw& d) {
            return d.mode == CanvasDrawMode::Override && !d.placements.empty();
        });
        canvas_bind_set(canvas_bind_, set);
        return canvas_raster_set(canvas_raster_, std::move(set));
    }
    void set_canvas_shown_receivers(std::span<const u32> placements) override { live_.set_canvas_shown_placements(placements); }
    CanvasStatus canvas_status(u64 canvas) const override { return canvas_raster_status(canvas_raster_, canvas); }
    PreviewExtension* add_extension(std::unique_ptr<PreviewExtension>, bool game_ui);
    std::span<const BlendedDraw> blended_order() const noexcept override { return sorted_draws_; }
    bool set_batch_law(std::size_t batch, const codecs::MaterialLawParams& law) override {
        if (batch >= materials_.batch_law.size()) return false;
        materials_.batch_law[batch] = law;
        materials_.batch_law[batch].layer_row = static_cast<u32>(batch);
        count_law_batches();
        return true;
    }
    bool set_batch_layers(std::size_t batch, const codecs::MaterialLayerLaws& layers) override {
        if (batch >= materials_.batch_layers.size()) return false;
        materials_.batch_layers[batch] = layers;
        ++batch_layers_version_;
        return true;
    }
    void set_show_volumes(bool show) override {
        set_view_layers(show ? view_layers_ | kViewBounds : view_layers_ & ~kViewBounds);
    }
    void set_view_layers(u32 layers) override {
        overlay_stale_ = overlay_stale_ || layers != view_layers_;
        view_layers_ = layers;
    }
    void set_grid_height(f32 height) override {
        overlay_stale_ = overlay_stale_ || height != grid_height_;
        grid_height_ = height;
    }
    std::vector<u8> runtime_light_bytes() const override {
        const RuntimeLightSet& set = runtime_lights_;
        std::vector<u8>        bytes;
        const auto             put = [&bytes](const void* at, std::size_t size) {
            bytes.insert(bytes.end(), static_cast<const u8*>(at), static_cast<const u8*>(at) + size);
        };
        put(set.lights.data(), set.lights.size() * sizeof(RuntimeLightGpu));
        for (const u32 field : {set.primary_count, set.level_first, set.level_slots, set.other_directional, set.primary_slot}) {
            put(&field, sizeof field);
        }
        const u8 shadowed = set.cascade_shadowed ? 1 : 0;
        put(&shadowed, 1);
        put(&set.primary_direction, sizeof set.primary_direction);
        put(&set.primary_filter_size, sizeof set.primary_filter_size);
        return bytes;
    }
    std::vector<u8> actors_hidden_in_game() const override {
        return live_.actors_hidden_in_game(unscripted_instance_models_);
    }
    bool set_instance_world(ActorId, const Mat4& world) override;
    void set_selection(std::span<const ActorId>) override;
    void set_highlight(std::span<const ActorId> actors) {
        highlight_placements_.clear();
        for (ActorId id : actors) {
            const u32 actor = live_.actor_index(id);
            if (actor == LiveScene::kNone) continue;
            const std::span<const u32> placements = live_.placements_of(actor);
            highlight_placements_.insert(highlight_placements_.end(), placements.begin(), placements.end());
        }
    }
    void set_vis_preview(std::span<const ActorId> culled, VisPreviewMask mask) override {
        live_.set_preview_culled(mask == VisPreviewMask::Off ? std::span<const ActorId>{} : culled);
        vis_preview_ = mask;
    }
    VisPreviewMask vis_preview_{VisPreviewMask::Off};
    void set_user_hidden(std::span<const ActorId> hidden, std::span<const ActorId> locked) override {
        live_.set_user_hidden(hidden);
        live_.set_user_locked(locked);
    }
    void set_stale_hatch(std::span<const ActorId>) override;
    void set_probe_lit(std::span<const ActorId>, u16 light_mask) override;
    void set_unbaked_fallback(std::span<const ActorId>) override;
    void set_layers(std::vector<LiveScene::LayerScene>) override;
    void set_face_overlay(FaceOverlay) override;
    // Only what the viewport draws can be picked.
    std::optional<PickHit> pick(const Ray& ray) const override {
        const u32 layers = game_view_ ? 0u : view_layers_;
        PickFilter filter{(layers & kViewMarkers) != 0, (layers & kViewHiddenInGame) != 0, unscripted_instance_models_, false};
        filter.user_hidden = false;
        filter.user_locked = false;
        return live_.pick(ray, nullptr, filter);
    }
    const LiveScene&       live_scene() const noexcept override { return live_; }

    Status attach_window(NativeWindow, u32 width, u32 height) override;
    Status resize(u32 width, u32 height) override;
    Status render_and_present(const FlyCamera&) override;

    ID3D12Device*       device() const noexcept override { return device_.get(); }
    ID3D12CommandQueue* queue() const noexcept override { return queue_.get(); }
    Status              render_to(const RenderTargetView&, const FlyCamera&) override;

    Result<CapturedFrame>    capture(const FlyCamera&, u32 width, u32 height, const CaptureOptions&) override;
    Result<CapturedHdrFrame> capture_with_source(const FlyCamera&, u32 width, u32 height) override;
    bool                                 shading_ready() const override;
    bool                                 ball_capture_free() const override;
    Result<CaptureTicket>                submit_capture(const FlyCamera&, u32 w, u32 h, const CaptureOptions&) override;
    std::optional<Result<CapturedFrame>> try_collect(CaptureTicket) override;
    Result<CapturedFrame>                read_capture(u32 width, u32 height, bool draw_ids);

    Result<CapturedHdrCube> capture_cube(const CubeCaptureRequest& request) override {
        u32 face_index = 0;
        return route_capture_cube(request, [this, &face_index](const Mat4& view_proj, Vec3 eye, u32 size, CaptureMode mode,
                                                               const ProbeContent& content) {
            gpusafe::set_phase("capture face", face_index + 1, 6);
            const auto      started = std::chrono::steady_clock::now();
            Result<HdrFace> face = render_hdr_face(FaceView{view_proj, eye, mode, content}, size);
            const double    ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count()
                              - pipeline_wait_ms_;
            if (face_index < 6) stats_.cube_face_ms[face_index] = ms;
            ++face_index;
            return face;
        });
    }
    void set_capture_residency(CaptureResidency residency) override { capture_residency_ = residency; }
    void hold_textures(bool held) override { textures_held_ = held; }
    bool drain_for_release();
    echo::gpusafe::GpuParking::Completed release_progress() const;
    Status set_runtime_lights(std::span<const bakes::BakeLight> lights) override;
    Status set_probe_cubes(std::span<const u8> sidecar) override;
    Status set_probe_set(std::span<const u8> resource, std::span<const u8> sidecar) override;

    std::span<const StageInfo> stages() const noexcept override { return stages_; }
    const PreviewStats&        stats() const noexcept override { return stats_; }
    void wait_for_shading() override { pipelines_->wait_idle(); }
    bool shading_upgrade_ready() const override { return (frame_stand_in_ && pipelines_->idle()) || staged_gi_ || staged_probes_; }
    void abandon_shading() override { pipelines_->abandon(); }
    void set_shading_cancel(const std::atomic<bool>* cancel) override { shading_cancel_ = cancel; }
    void hold_pipelines(bool held) override { pipelines_->hold(held); }
    unsigned pipeline_compiles_peak() const override { return pipelines_ ? pipelines_->peak_compiling() : 0; }
    std::span<const u32>       texture_resident_mips() const noexcept override { return texture_mips_; }
    std::string_view           adapter_name() const noexcept override { return adapter_name_; }
    bool                       has_window() const noexcept override { return static_cast<bool>(swapchain_); }

    ~Preview() override;

private:
    // `ReadbackWithSource` is `Readback` plus a copy of the tonemap resolve's HDR input, taken in
    // the same command list so the two images are the same frame rather than two renders.
    enum class Sink { Present, Readback, ReadbackWithSource, External };

    Status create_device();
    Status create_pipelines();
    Status create_static_geometry();
    Status create_srv_heap(UINT textures, bool replace = false);
    void   write_lightmap_srv();
    Status ensure_upload_queue();
    Status open_upload_list();
    void   park_upload(const char* what, u64 target, std::vector<Tracked> objects);
    void   write_probe_srv();
    void   rebind_moved_probes(const LiveScene::Dirty&);
    Status upload_runtime_lights();
    Status write_batch_layers();
    Status upload_material_passes(std::size_t param_dwords);
    UINT64 material_pass_slice_bytes() const {
        return UINT64{material_passes_capacity_} * sizeof(MaterialPassGpu) + UINT64{material_params_capacity_} * sizeof(f32);
    }
    void   refresh_document_lights(const model::Document&);
    void   write_volume_srvs();
    void   rebind_moved_volumes(const LiveScene::Dirty&, std::span<const GpuInstance> meshes);
    void   rebind_lightmaps(const model::Document*, bool tables_changed);
    // Binds the placements, again when the unbaked fallback moves a placement on or off probe light.
    void   bind_placements();
    void   apply_layer_gi();
    Status ensure_targets(u32 width, u32 height);
    Status ensure_readback(u32 width, u32 height);
    Status ensure_source_readback(u32 width, u32 height);
    Status ensure_draw_id_targets(u32 width, u32 height);
    struct FrameSlot;
    struct GpuArray {
        Tracked buffer;
        UINT    capacity{};
        UINT    count{};
        Tracked grown;              // allocated for the next upload, swapped in only when it is recorded
        UINT    grown_capacity{};
    };
    Status reserve_instances(GpuArray&, std::size_t count);
    Status record_scene_uploads(ID3D12GraphicsCommandList*, FrameSlot&,
                                D3D12_GPU_VIRTUAL_ADDRESS& overlay_va, UINT& overlay_count);
    void   upload_instances(ID3D12GraphicsCommandList*, FrameSlot&, UINT64& cursor, GpuArray&,
                            std::span<const GpuInstance>, bool all, std::span<const u32> slots);
    void   release_retired(bool all = false);
    void   sync_live_counters();
    Status upload_textures();
    void   abandon_texture(std::size_t index);
    void   start_texture_streaming();
    Status stream_textures(ID3D12GraphicsCommandList* list, const ResidencyView& view, bool settle, bool full_chain);
    bool   resize_texture(ID3D12GraphicsCommandList* list, u32 index, u32 mips,
                          const std::vector<std::vector<u8>>* fresh);
    void   write_texture_srv(UINT index);
    UINT   material_array_base() const noexcept;
    void   extend_library(bool retry_tried);
    void   extend_library_from(std::span<const SceneClass> classes, ShaderSetLink* link);
    void   append_materials(MaterialScene extra, u32 batches);
    void   create_new_textures(std::size_t first_new);
    void   bind_decal_textures();
    Status ensure_decal_buffer(const DecalClusterGrid& grid);
    void   write_decal_frame(const DecalView& view, FrameConstants& constants);
    void   assign_materials(MaterialScene extra, std::span<const u32> slots);
    void   count_law_batches();
    void   relink_changed_models(const StaticInstances& before);
    void   patch_materials(const ChangedAssets& changed);
    Status record_library_uploads(ID3D12GraphicsCommandList*);
    Status record_lightmap_uploads(ID3D12GraphicsCommandList*, FrameSlot&, UINT64& cursor);
    UINT64 lightmap_upload_bytes() const noexcept {
        const std::size_t words[kLightmapBuffers] = {lightmaps_.placement_rows.size(), lightmaps_.row_records.size(),
                                                     lightmaps_.uv_pool.size(), lightmaps_.volumes.placement_volume.size(),
                                                     lightmaps_.probes.placement_probe.size(), lightmaps_.probes.boxes.size() * 8};
        UINT64 bytes = 256;
        for (u32 b = 0; b < kLightmapBuffers; ++b) bytes += lightmap_dirty_[b] ? ((words[b] * sizeof(u32) + 255) & ~UINT64{255}) : 0;
        return bytes;
    }
    // A cube face (probe_capture.cpp): an explicit view-projection instead of the camera's, and no
    // overlay, selection or hatch. Probe mode also leaves out the markers, draws the material law and
    // takes what it draws from `content`, not from the preview's options.
    struct FaceView {
        Mat4         view_proj;
        Vec3         eye;
        CaptureMode  mode;
        ProbeContent content;
    };
    Status render_frame(const FlyCamera&, u32 width, u32 height, Sink,
                        const RenderTargetView* external = nullptr, bool selection_outline = true,
                        const FaceView* face = nullptr);
    Result<HdrFace> render_hdr_face(const FaceView&, u32 size);
    Result<HdrFace> display_face(u32 size);
    Status wait_for_gpu();
    Status check_device_removed(const char* where);
    void   destroy_swapchain_targets();
    void   read_previous_timestamps();
    void   stamp(ID3D12GraphicsCommandList*, UINT slot);
    void   write_hdr_srv();
    void   drain_validation();

    D3D12_CPU_DESCRIPTOR_HANDLE rtv_at(UINT index) const noexcept;
    D3D12_CPU_DESCRIPTOR_HANDLE srv_cpu_at(UINT index) noexcept;
    void   write_null_srvs();
    std::string srv_slot_name(UINT slot) const;
    D3D12_GPU_DESCRIPTOR_HANDLE srv_gpu_at(UINT index) const noexcept;

    PreviewOptions             options_;
    Com<IDXGIFactory6>         factory_;
    Com<ID3D12Device>          device_;
    Com<ID3D12CommandQueue>    queue_;
    Com<ID3D12Fence>           fence_;
    Com<ID3D12InfoQueue>       info_queue_;
    Com<ID3D12Fence>           split_fence_;   // ECHO_D3D12_SPLIT_STAGES: WARP-only stage bisection
    u64                        split_value_{0};
    HANDLE                     fence_event_{};
    u64                        fence_next_{1};
    // prepare_lightmap_scene's own queue, list and fence; upload_mutex_ makes its callers take turns.
    std::mutex                     upload_mutex_;
    Com<ID3D12CommandQueue>        upload_queue_;
    Com<ID3D12CommandAllocator>    upload_allocator_;
    Com<ID3D12GraphicsCommandList> upload_list_;
    Com<ID3D12Fence>               upload_fence_;
    HANDLE                         upload_event_{};
    u64                            upload_fence_next_{1};

    // Lighting uploaded over several frames on the upload queue and installed once its last chunk has run;
    // until then the frames keep drawing the lighting already bound.
    struct StagedCopy {
        Tracked*                                        texture{};
        const std::vector<u8>*                          texels{};   // tight, in subresource order
        u64*                                            fnv1a{};    // hashed as the bytes are staged, when set
        std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> footprints;
        std::vector<UINT>                               row_counts;
        std::vector<UINT64>                             row_bytes;
        std::vector<UINT64>                             source_offsets;
        u32                                             next{};   // first subresource not yet recorded
    };
    struct StagedUpload {
        enum class Kind { LayerGi, ProbeSet } kind{};
        LightmapScene           arrays;   // LayerGi: the merged arrays; their texels feed the copies
        Tracked                 gi, dir_occ, pun_occ, ao0, ao1;
        ProbeScene              probes;   // ProbeSet
        std::vector<u8>         probe_texels;
        Tracked                 cubes;
        std::vector<StagedCopy> copies;
        std::size_t             next_copy{};
        Tracked                 staging;   // one chunk, rewritten only once the upload queue is idle
        u8*                     staging_cpu{};
        UINT64                  staging_bytes{};
        u64                     last_target{};   // upload fence value of the newest recorded chunk
    };
    enum class StagedStep { Pending, Done, Failed };
    std::unique_ptr<StagedUpload> staged_gi_;
    std::unique_ptr<StagedUpload> staged_probes_;
    Status     stage_texture(StagedUpload&, Tracked& out, DXGI_FORMAT, u32 width, u32 height, u32 array_size, u32 mips,
                             const std::vector<u8>& texels, u64* fnv1a = nullptr);
    Status     start_staged(StagedUpload&);
    StagedStep advance_staged(StagedUpload&, bool settle);
    void       record_staged_chunk(StagedUpload&);
    void       install_staged(StagedUpload&);
    void       drop_staged(std::unique_ptr<StagedUpload>&);
    Status     advance_staged_uploads(bool settle);
    Status     swap_lighting_views();
    void       retire(Tracked&);

    struct FrameSlot {
        Com<ID3D12CommandAllocator> allocator;
        u64                         fence_value{};
        // This frame's slice of the upload ring: free again once the slot's fence has passed,
        // which render_frame waits for anyway, so edits never drain the queue.
        Tracked                     upload;
        u8*                         upload_cpu{};
        UINT64                      upload_size{};
    };
    std::array<FrameSlot, kMaxFramesInFlight> frames_;
    UINT                                      frame_index_{};
    UINT                                      frames_in_flight_{2};

    Com<ID3D12GraphicsCommandList> list_;
    Com<ID3D12DescriptorHeap>      rtv_heap_;
    Com<ID3D12DescriptorHeap>      dsv_heap_;
    Com<ID3D12DescriptorHeap>      srv_heap_;
    std::vector<u8>                srv_written_;   // per heap slot: a view writer reached it since the heap was made
    UINT                           rtv_stride_{};
    UINT                           srv_stride_{};
    UINT                           srv_capacity_{};

    Com<ID3D12RootSignature> scene_root_;
    Com<ID3D12RootSignature> resolve_root_;
    Com<ID3D12PipelineState> pso_depth_;
    // The forward shader's pipeline states for one fixed-function state: the generic shader (no shader
    // programs, scene_generic.hlsl) draws every other batch and stands in for a program's batch until the
    // worker threads finish its chunk (scene.hlsl compiled with ECHO_PROGRAM_CHUNK).
    struct ForwardPso {
        struct Chunk {
            Com<ID3D12PipelineState>                   pso;
            std::shared_ptr<dx::PipelineCompiler::Job> job;
            bool                                       requested{};
        };
        Com<ID3D12PipelineState>                 generic;
        D3D12_GRAPHICS_PIPELINE_STATE_DESC       desc{};   // the chunks' desc, less the PS
        bool                                     dual_source{};
        std::array<Chunk, kShaderProgramChunks>  chunks;
    };
    static constexpr u32 kNoChunk = ~0u;
    std::unique_ptr<dx::PipelineCompiler> pipelines_;
    const std::atomic<bool>*              shading_cancel_{};
    bool frame_full_pipelines_{};   // decided once per frame, so a frame never mixes stand-in and full shading
    bool frame_stand_in_{};
    u32  pipeline_failures_{};
    struct ForwardPsoRequest {
        ForwardPso*                        out;
        D3D12_GRAPHICS_PIPELINE_STATE_DESC desc;   // its PS is replaced
        bool                               dual_source;
    };
    void make_forward_psos(std::span<const ForwardPsoRequest>);
    static u32 blend_pso_key(const BatchPass&);
    ForwardPsoRequest blend_pso_request(const BatchPass&, ForwardPso& out) const;
    void prepare_blend_psos();
    static u32 program_chunk(const BatchPass&);
    ID3D12PipelineState* forward_pso(ForwardPso&, u32 chunk);
    void request_chunk(ForwardPso&, u32 chunk);
    ForwardPso pso_forward_;
    Com<ID3D12PipelineState> pso_overlay_;
    Com<ID3D12PipelineState> pso_face_fill_;
    Com<ID3D12PipelineState> pso_face_line_;
    Com<ID3D12PipelineState> pso_outline_;
    Com<ID3D12PipelineState> pso_silhouette_;   // back faces only: the surface before them hides all but the edge around it
    Com<ID3D12PipelineState> pso_debug_overdraw_;   // null if the device refused it: Overdraw then draws shaded
    ID3D12PipelineState* blend_pso(const BatchPass&, u32 chunk);
    ID3D12PipelineState* draw_id_pso(const BatchPass&, bool translucent_layer);
    ForwardPso pso_depth_clip_;   // the prepass of alpha-tested batches: clips, writes depth
    // The sun cascades (cascade_fit.hpp, cascade_shadows.hlsl): casters into one 4x MSAA depth layer
    // per cascade in turn, converted to moments and blurred into that cascade's slice of cascade_moments_.
    Com<ID3D12PipelineState> pso_cascade_depth_;
    ForwardPso pso_cascade_clip_;
    Com<ID3D12RootSignature> cascade_root_;
    Com<ID3D12RootSignature> bloom_root_;
    Com<ID3D12PipelineState> pso_bloom_threshold_;
    Com<ID3D12PipelineState> pso_bloom_resample_;
    Com<ID3D12PipelineState> pso_bloom_blur_;
    Com<ID3D12PipelineState> pso_bloom_kawase_;
    Com<ID3D12PipelineState> pso_cascade_moments_;
    Com<ID3D12PipelineState> pso_cascade_blur_;
    Tracked                  cascade_depth_;
    Tracked                  cascade_moments_;
    Tracked                  cascade_scratch_[2];
    Status ensure_cascade_targets();
    void   write_cascade_views();
    D3D12_GRAPHICS_PIPELINE_STATE_DESC forward_desc_{};
    std::unordered_map<u32, ForwardPso> blend_psos_;   // by blend_pso_key
    std::vector<BatchCentre> batch_centres_;
    std::vector<SortedDraw>  sorted_draws_;
    u32 blend_pso_failures_{};
    Com<ID3D12PipelineState> pso_resolve_;

    Tracked cube_vertices_;
    Tracked cube_indices_;
    UINT    cube_vertex_count_{};
    UINT    cube_index_count_{};


    // Real geometry. One vertex buffer, one index buffer and one instance buffer for the whole
    // level: a batch is an index range plus an instance run inside them, so drawing the level costs
    // one root-SRV rebind and one DrawIndexedInstanced per submesh -- never per placement.
    Tracked  mesh_vertices_;
    Tracked  mesh_indices_;
    Tracked  mesh_env_light_;   // MeshScene::env_lighting, read by the VS at t19
    Tracked  mesh_staging_;
    UINT     mesh_index_count_{};
    UINT64   mesh_vertex_capacity_{};   // bytes; the buffers grow when extend_library appends
    UINT64   mesh_index_capacity_{};
    std::size_t mesh_vertices_on_gpu_{};
    std::size_t mesh_indices_on_gpu_{};
    std::vector<u32> pending_textures_;   // created and in the heap, texels not yet copied
    AssetSources     asset_sources_{};
    u32              view_layers_{kViewMarkers | kViewMarkerCubes};
    bool             material_law_{kPreviewMaterialLawByDefault};
    bool             volume_lighting_{kPreviewVolumeLightingByDefault};
    bool             ambient_specular_{kPreviewAmbientSpecularByDefault};
    bool             rim_lighting_{kPreviewRimLightingByDefault};
    bool             specular_map_{kPreviewSpecularMapByDefault};
    bool             backdrop_{kPreviewBackdropByDefault};
    std::vector<model::BackdropPiece> hidden_backdrop_;
    bool             instance_models_{kPreviewInstanceModelsByDefault};
    bool             unscripted_instance_models_{kPreviewUnscriptedInstanceModelsByDefault};
    bool             bloom_{kPreviewBloomByDefault};
    float            shader_time_{};
    bool             placeholder_probe_{};
    bool             program_emissive_{true};
    ThumbnailLighting thumbnail_lighting_{ThumbnailLighting::Off};
    bool             blending_{kPreviewBlendingByDefault};
    bool             game_view_{false};
    bool             dim_unselected_{false};
    bool             selection_line_only_{false};
    bool             selection_map_light_{false};
    bool             dim_layers_{false};
    DebugView        debug_view_{DebugView::Off};
    bool             overlay_stale_{false};
    f32              grid_height_{0.f};
    bool             face_overlay_stale_{false};

    // The level's base-colour textures. One committed resource each, one SRV each in the heap
    // above, and a per-batch descriptor-table change in the forward pass -- no bindless array, so
    // the binding shape is the one the game's own root signatures will drop into.
    MaterialScene        materials_;
    DecalScene           decals_;
    std::vector<std::array<u32, kDecalTextures>> decal_slots_;   // per decal row: its textures' material_maps indices
    DecalFrame           decal_frame_;
    std::vector<Tracked> textures_;
    Tracked              default_texture_;

    // Baked GI: the GI array and the three buffers scene.hlsl's vertex shader resolves LIGHTUV from.
    // The GI array is uploaded once per level; the three binding buffers ride the frame's upload
    // ring whenever an edit rebinds them, so an edit never drains the queue.
    LightmapScene lightmaps_;
    LightmapScene level_gi_arrays_;   // the open level's GI arrays with texels; the layers' are merged onto a copy
    Tracked       lightmap_gi_;
    Tracked       lightmap_dir_occ_;
    Tracked       lightmap_pun_occ_;
    Tracked       lightmap_ao0_, lightmap_ao1_;
    // The runtime direct term's lights (runtime_lights.hpp), in an upload-heap buffer the pixel
    // shader reads directly; replaced only at level load and by set_runtime_lights.
    RuntimeLightSet runtime_lights_;
    bakes::DocumentLightRig light_rig_;   // the document lights runtime_lights_ packs, and their owners
    std::vector<u64>        punocc_covered_;   // punocc_light_keys of the lights the bound lightmap was made with
    // kMaxFramesInFlight slices, persistently mapped: each frame copies the set into its own slice,
    // so an edit that moves a light never waits for the GPU.
    Tracked         runtime_lights_buffer_;
    Tracked         decal_buffer_;             // per frame in flight: kDecalRecordsBytes of SGDecal records, then the cluster words
    u8*             decal_cpu_{};
    UINT64          decal_slice_bytes_{};
    // t8, materials_.batch_layers, sliced the same way: a change marks every slice stale and each is
    // rewritten when its frame comes round, so a material edit or an asset append never drains the GPU.
    Tracked         batch_layers_buffer_;
    u8*             batch_layers_cpu_{};
    std::size_t     batch_layers_capacity_{};   // rows per slice
    u64             batch_layers_version_{1};
    std::array<u64, kMaxFramesInFlight> batch_layers_slice_version_{};
    Tracked         material_passes_buffer_;   // kMaxFramesInFlight slices of MaterialPassGpu, one row per batch
    u8*             material_passes_cpu_{};
    std::size_t     material_passes_capacity_{};
    std::size_t     material_params_capacity_{};   // f32s after the rows in every slice
    // The frame's pass rows in cached memory: the upload slice is write-combined, so a draw that reads it back
    // (pass_row_of, per draw) stalls on every uncached load.
    std::vector<MaterialPassGpu> pass_rows_cpu_;
    std::vector<f32>             pass_params_cpu_;
    std::vector<MaterialPassGpu> canvas_pass_rows_cpu_;
    u8*             runtime_lights_cpu_{};
    std::size_t     runtime_lights_capacity_{};   // lights per slice
    // Re-derived from the Document on every edit that can move or change a light (level-load lights);
    // false once set_runtime_lights hands the preview a caller-chosen set.
    bool            runtime_lights_follow_document_{};
    Tracked       lightmap_buffers_[kLightmapBuffers];
    UINT64        lightmap_capacity_[kLightmapBuffers]{};
    bool          lightmap_dirty_[kLightmapBuffers]{};
    std::vector<Tracked> volume_textures_;   // k_irradiance_0..3 per volume, at kSrvVolumeFirst, then the shadow atlas
    Tracked       probe_cubes_;              // BC6H_UF16 cube array, 6 slices per probe, 9 mips
    CaptureResidency     capture_residency_ = CaptureResidency::Streaming;
    bool                 textures_held_{};
    double               pipeline_wait_ms_ = 0.0;   // the last render_frame's wait for pipeline compiles
    Com<ID3D12PipelineState> pso_depth_alpha_;     // the alpha-tested prepass's own PS (ps_depth_clip)
    Com<ID3D12PipelineState> pso_cascade_alpha_;   // and the cascade casters'
    Tracked       volume_rows_;              // per volume: k_irradiance_transform's four float4 rows, the shadow box
    Tracked              texture_staging_;
    u8*                  texture_staging_cpu_{};
    UINT64               texture_staging_bytes_{};
    u64                  texture_bytes_{};
    TextureResidencyPlan             residency_plan_;
    std::vector<BatchGeometry>       batch_geometry_;     // of live_.mesh(): emptied where live_ is reset
    std::size_t                      residency_batches_{};
    u32                              rest_streaming_{};   // frames that install and drop no texture levels
    std::unique_ptr<TextureStreamer> streamer_;
    std::vector<u32>                 texture_mips_;       // per materials_.textures: levels resident now
    std::vector<u32>                 texture_inflight_;   // the count a pending read raises it to; 0: none
    u64                              texture_texel_bytes_{};

    Tracked constant_buffer_;
    ResolvedLook look_;
    FogRows      fog_rows_;
    u8*     constant_cpu_{};

    Tracked hdr_target_;
    Tracked bloom_half_;
    Tracked bloom_quarter_;
    Tracked bloom_scratch_;
    Tracked depth_target_;
    Tracked scene_depth_;   // k_non_msaa_depth: the prepass depth, copied before the forward pass
    Tracked shaft_depth_;   // the depth after every opaque pass, copied before the light shafts
    Tracked display_target_;
    u32     target_width_{};
    u32     target_height_{};

    Com<IDXGISwapChain3> swapchain_;
    Tracked              backbuffers_[kSwapchainBuffers];
    HWND                 window_{};
    u32                  window_width_{};
    u32                  window_height_{};

    Tracked readback_;
    u32     readback_width_{};
    u32     readback_height_{};

    // Allocated only on the oracle path, so an editor session never carries the extra 8 bytes a
    // pixel.
    Tracked source_readback_;
    u32     source_readback_width_{};
    u32     source_readback_height_{};

    // Render sanity's draw ids (CaptureOptions::draw_ids), allocated on first request.
    bool                     draw_ids_wanted_{};
    std::vector<u32>         highlight_placements_;   // a capture's CaptureOptions::highlight, while it renders
    // The material ball of the capture being recorded (CaptureOptions::ball); kNoBallBatch outside one. Two
    // buffers, each reused only once the frame that read it has finished.
    static constexpr std::size_t kNoBallBatch = ~std::size_t{0};
    struct BallBuffer {
        Tracked buffer;
        UINT64  capacity{};
        UINT64  fence{};
    };
    std::array<BallBuffer, 2>  ball_buffers_;
    std::size_t                ball_batch_{kNoBallBatch};
    std::size_t                ball_slot_{};
    Vec3                       ball_at_{};
    bool                       ball_neutral_{};
    D3D12_VERTEX_BUFFER_VIEW   ball_vbv_{};
    D3D12_INDEX_BUFFER_VIEW    ball_ibv_{};
    D3D12_GPU_VIRTUAL_ADDRESS  ball_instance_va_{};
    u32                        ball_index_count_{};
    Status prepare_ball(const BallPlacement&);
    void   finish_ball();
    // The one non-blocking capture in flight (submit_capture).
    struct AsyncCapture {
        u64  fence{};
        u32  serial{};
        u32  width{}, height{};
        bool draw_ids{};
    };
    // The async capture's own targets and readback (MCP_DESIGN 16.1). They are swapped into the members above only
    // while submit_capture records and try_collect reads, so a viewport frame never resizes, drains or overwrites them;
    // their views live in their own descriptor slots, so swapping rewrites nothing an in-flight frame reads.
    struct CaptureTargets {
        Tracked hdr, depth, scene_depth, shaft_depth, display, bloom_half, bloom_quarter, bloom_scratch, readback;
        u32     width{}, height{}, readback_width{}, readback_height{};
        u64     fence{};   // the last capture recorded into this set
    };
    CaptureTargets              capture_targets_;
    bool                        capture_targets_active_{};
    void                        swap_capture_targets();
    void                        write_target_srvs();
    UINT                        target_slot(UINT index) const noexcept;
    D3D12_CPU_DESCRIPTOR_HANDLE depth_dsv() const noexcept;
    D3D12_CPU_DESCRIPTOR_HANDLE cascade_dsv() const noexcept;
    std::optional<AsyncCapture> async_capture_;
    bool                        submitting_async_{};
    std::optional<std::vector<u32>> picture_textures_;   // set while submit_capture draws a small picture: what it shows
    std::vector<u32>            textures_worn_by(std::span<const std::size_t> batches) const;
    u32                         async_serial_{};
    u64                         last_frame_fence_{};
    Tracked                  draw_id_target_;
    Tracked                  draw_id_readback_;
    u32                      draw_id_width_{};
    u32                      draw_id_height_{};
    Com<ID3D12PipelineState> draw_id_psos_[2][2];   // [depth fail][translucent layer]
    std::vector<ColourShader> colour_shaders_;          // per batch, this frame's colour pass

    Com<ID3D12QueryHeap> query_heap_;
    Tracked              query_readback_;
    u64                  timestamp_frequency_{1};
    unsigned             instance_id_{};   // names this preview's queues and lists in a DRED report

    std::vector<StageInfo>       stages_;
    PreviewStats                 stats_;
    std::string                  adapter_name_;
    std::vector<LineVertex>      overlay_;
    FaceOverlay                     face_overlay_;
    std::vector<FaceOverlayVertex>  face_fill_;
    std::vector<FaceOverlayVertex>  face_lines_;
    D3D12_GPU_VIRTUAL_ADDRESS       face_fill_va_{};
    D3D12_GPU_VIRTUAL_ADDRESS       face_lines_va_{};
    GizmoWirePass                   gizmo_wires_;
    VolumeLightPass                 volume_lights_;
    bool                            light_shafts_{true};
    CollisionPass                   collision_;
    const model::Document*       last_document_{};
    u64                          contract_revision_{};
    bool                         device_lost_{false};
    bool                         bindings_refused_{false};   // a frame failed its binding checks: nothing more is submitted
    bool                         views_stale_{false};        // a view-heap rebuild failed: the live heap views retired textures
    bool                         lifetime_mutant_planted_{false};
    bool                         capture_plant_done_{false};

    LiveScene                    live_;
    GpuArray                     markers_gpu_;
    GpuArray                     meshes_gpu_;
    std::vector<std::pair<Tracked, u64>> retired_;   // buffers still read by frames in flight
    std::vector<std::pair<Com<ID3D12DescriptorHeap>, u64>> retired_heaps_;
    std::vector<std::pair<Com<ID3D12Pageable>, u64>> retired_pageables_;   // what extensions retire (FrameCtx::retire)

    // UI_GIZMOS R0: the passes that plug into the frame (preview_hooks.hpp), in call order.
    struct Extension {
        std::unique_ptr<PreviewExtension> pass;
        bool                              game_ui{};   // under the kill switch
        DescriptorAlloc                   descriptors;
    };
    std::vector<Extension> extensions_;
    PreviewExtension*      occlusion_probe_{};
    PreviewExtension*      canvas_raster_{};
    PreviewExtension*      canvas_bind_{};
    bool                   game_ui_{true};
    bool                   game_ui_forced_off_{false};   // ECHO_NO_GAME_UI=1
    bool                   canvas_receivers_{};          // the canvas set has Override rows to bind
    bool                   canvas_receivers_drawn() const noexcept { return canvas_receivers_ && game_ui_; }
    bool                   receiver_markers_drawn_{};    // ECHO_PREVIEW_RECEIVER_MARKERS=1, canvas_bind_tests' must-fail
    bool                   canvas_pass_maps_off_{};      // ECHO_PREVIEW_CANVAS_PASS_MAPS_OFF=1, canvas_bind_tests' must-fail
    bool                   prepass_canvas_clip_off_{};   // ECHO_PREVIEW_PREPASS_CANVAS_CLIP_OFF=1, canvas_bind_tests' must-fail
    u64                    srv_generation_{};
    static constexpr u32   kRemappedTexture = MaterialScene::kNoTexture - 1;   // a bind no batch texture equals
    void     refresh_extension_descriptors();
    FrameCtx idle_frame_ctx();
    bool     remap_batch_texture(std::size_t batch, u32 instance, u32 texture, D3D12_GPU_DESCRIPTOR_HANDLE& out);
    u32      batch_texture_run(std::size_t batch, u32 first, u32 count);
    std::vector<u32>             upload_order_;
};

D3D12_CPU_DESCRIPTOR_HANDLE Preview::rtv_at(UINT index) const noexcept {
    if (capture_targets_active_ && index <= kRtvBloomScratch) index += kRtvCaptureFirst;
    D3D12_CPU_DESCRIPTOR_HANDLE handle = rtv_heap_->GetCPUDescriptorHandleForHeapStart();
    handle.ptr += static_cast<SIZE_T>(index) * rtv_stride_;
    return handle;
}

D3D12_CPU_DESCRIPTOR_HANDLE Preview::depth_dsv() const noexcept {
    D3D12_CPU_DESCRIPTOR_HANDLE handle = dsv_heap_->GetCPUDescriptorHandleForHeapStart();
    if (capture_targets_active_) handle.ptr += 2 * static_cast<SIZE_T>(device_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_DSV));
    return handle;
}

// Slot 1, between the swap-chain depth (0) and the capture depth (2): one cascade target serves both.
D3D12_CPU_DESCRIPTOR_HANDLE Preview::cascade_dsv() const noexcept {
    D3D12_CPU_DESCRIPTOR_HANDLE handle = dsv_heap_->GetCPUDescriptorHandleForHeapStart();
    handle.ptr += device_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_DSV);
    return handle;
}

UINT Preview::target_slot(UINT index) const noexcept {
    if (!capture_targets_active_) return index;
    switch (index) {
        case kSrvHdrSource: return kSrvCaptureTargets;
        case kSrvBloomHalf: return kSrvCaptureTargets + 1;
        case kSrvBloomQuarter: return kSrvCaptureTargets + 2;
        case kSrvBloomScratch: return kSrvCaptureTargets + 3;
        case kSrvSceneDepth: return kSrvCaptureTargets + 4;
        case kSrvShaftDepth: return kSrvCaptureTargets + 5;
        default: return index;
    }
}

void Preview::swap_capture_targets() {
    using std::swap;
    CaptureTargets& c = capture_targets_;
    swap(hdr_target_, c.hdr);
    swap(depth_target_, c.depth);
    swap(scene_depth_, c.scene_depth);
    swap(shaft_depth_, c.shaft_depth);
    swap(display_target_, c.display);
    swap(bloom_half_, c.bloom_half);
    swap(bloom_quarter_, c.bloom_quarter);
    swap(bloom_scratch_, c.bloom_scratch);
    swap(readback_, c.readback);
    swap(target_width_, c.width);
    swap(target_height_, c.height);
    swap(readback_width_, c.readback_width);
    swap(readback_height_, c.readback_height);
    capture_targets_active_ = !capture_targets_active_;
}

void Preview::write_target_srvs() {
    write_hdr_srv();
    swap_capture_targets();
    write_hdr_srv();
    swap_capture_targets();
}

// Every view writer goes through here, so the slot is recorded as written.
D3D12_CPU_DESCRIPTOR_HANDLE Preview::srv_cpu_at(UINT index) noexcept {
    index = target_slot(index);
    if (index < srv_written_.size()) srv_written_[index] = 1;
    D3D12_CPU_DESCRIPTOR_HANDLE handle = srv_heap_->GetCPUDescriptorHandleForHeapStart();
    handle.ptr += static_cast<SIZE_T>(index) * srv_stride_;
    return handle;
}

D3D12_GPU_DESCRIPTOR_HANDLE Preview::srv_gpu_at(UINT index) const noexcept {
    index = target_slot(index);
    D3D12_GPU_DESCRIPTOR_HANDLE handle = srv_heap_->GetGPUDescriptorHandleForHeapStart();
    handle.ptr += static_cast<UINT64>(index) * srv_stride_;
    return handle;
}

// Before ensure_targets allocates, every slot here gets a null view: the forward PS binds t21 on every frame.
void Preview::write_hdr_srv() {
    if (!srv_heap_) return;
    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.Format = kHdrFormat;
    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Texture2D.MipLevels = 1;
    device_->CreateShaderResourceView(hdr_target_.get(), &srv, srv_cpu_at(kSrvHdrSource));
    srv.Format = kBloomFormat;
    device_->CreateShaderResourceView(bloom_half_.get(), &srv, srv_cpu_at(kSrvBloomHalf));
    device_->CreateShaderResourceView(bloom_quarter_.get(), &srv, srv_cpu_at(kSrvBloomQuarter));
    device_->CreateShaderResourceView(bloom_scratch_.get(), &srv, srv_cpu_at(kSrvBloomScratch));
    srv.Format = kSceneDepthFormat;
    device_->CreateShaderResourceView(scene_depth_.get(), &srv, srv_cpu_at(kSrvSceneDepth));
    device_->CreateShaderResourceView(shaft_depth_.get(), &srv, srv_cpu_at(kSrvShaftDepth));
}

// Null views until ensure_cascade_targets allocates: the scene pass binds t12 on every frame.
void Preview::write_cascade_views() {
    if (!srv_heap_) return;
    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.Format = kCascadeMomentFormat;
    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Texture2DArray.MipLevels = 1;
    srv.Texture2DArray.ArraySize = kMaxCascades;
    D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
    uav.Format = kCascadeMomentFormat;
    uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2DARRAY;
    uav.Texture2DArray.ArraySize = kMaxCascades;
    device_->CreateShaderResourceView(cascade_moments_.get(), &srv, srv_cpu_at(kSrvCascadeMoments));
    device_->CreateUnorderedAccessView(cascade_moments_.get(), nullptr, &uav, srv_cpu_at(kUavCascadeMoments));
    srv.Texture2DArray.ArraySize = 1;
    uav.Texture2DArray.ArraySize = 1;
    for (UINT i = 0; i < 2; ++i) {
        device_->CreateShaderResourceView(cascade_scratch_[i].get(), &srv, srv_cpu_at(kSrvCascadeScratch + i));
        device_->CreateUnorderedAccessView(cascade_scratch_[i].get(), nullptr, &uav, srv_cpu_at(kUavCascadeScratch + i));
    }
    D3D12_SHADER_RESOURCE_VIEW_DESC depth{};
    depth.Format = DXGI_FORMAT_R32_FLOAT;
    depth.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DMS;
    depth.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    device_->CreateShaderResourceView(cascade_depth_.get(), &depth, srv_cpu_at(kSrvCascadeDepth));
}

// Allocated on the first frame that draws cascades. The GPU wait (once) keeps the descriptor rewrite
// off frames still in flight, which bound t12's null view.
Status Preview::ensure_cascade_targets() {
    Status status;
    if (cascade_moments_) return status;
    status = wait_for_gpu();
    if (!status.ok()) return status;
    D3D12_RESOURCE_DESC depth = texture2d_desc(DXGI_FORMAT_R32_TYPELESS, kCascadeResolution, kCascadeResolution,
                                               D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL);
    depth.SampleDesc.Count = kCascadeMsaa;
    D3D12_CLEAR_VALUE clear{};
    clear.Format = kDepthFormat;
    clear.DepthStencil.Depth = 1.f;
    const D3D12_RESOURCE_DESC scratch = texture2d_desc(kCascadeMomentFormat, kCascadeResolution, kCascadeResolution,
                                                       D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    D3D12_RESOURCE_DESC moments = scratch;
    moments.DepthOrArraySize = kMaxCascades;
    if (FAILED(create_committed(device_.get(), D3D12_HEAP_TYPE_DEFAULT, depth, D3D12_RESOURCE_STATE_DEPTH_WRITE, &clear, cascade_depth_))
        || FAILED(create_committed(device_.get(), D3D12_HEAP_TYPE_DEFAULT, scratch, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
                                   cascade_scratch_[0]))
        || FAILED(create_committed(device_.get(), D3D12_HEAP_TYPE_DEFAULT, scratch, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
                                   cascade_scratch_[1]))
        || FAILED(create_committed(device_.get(), D3D12_HEAP_TYPE_DEFAULT, moments, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, nullptr,
                                   cascade_moments_))) {
        cascade_depth_.resource.reset();
        cascade_scratch_[0].resource.reset();
        cascade_scratch_[1].resource.reset();
        cascade_moments_.resource.reset();
        status.add(blocking("RND.CASCADE.ALLOC", "the sun cascades' targets could not be allocated."));
        return status;
    }
    D3D12_DEPTH_STENCIL_VIEW_DESC dsv{};
    dsv.Format = kDepthFormat;
    dsv.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DMS;
    device_->CreateDepthStencilView(cascade_depth_.get(), &dsv, cascade_dsv());
    write_cascade_views();
    return status;
}

// The heap is recreated when a level needs more room than the last one. Every descriptor in it is
// written before it can be read: D3D12 does not require an unused slot to be initialised, but a
// stale view left over from a bigger level would be a real texture bound to the wrong batch, which
// is exactly the class of defect a count cannot see.
// `replace` writes every view into a new heap even when this one is big enough: a view in a heap a
// queued frame still reads must not change under it.
Status Preview::create_srv_heap(UINT textures, bool replace) {
    if (replace) ++stats_.srv_heap_rebuilds;
    Status     status;
    // Each texture has a Texture2D view and, material_array_base() slots later, a Texture2DArray view.
    const UINT needed = kSrvFirstTexture + 2 * textures + kMaxPreviewExtensions * kExtensionDescriptors;
    const bool fits = srv_heap_ && srv_capacity_ >= needed;
    if (fits && !replace) return status;

    const UINT capacity = fits ? srv_capacity_ : std::max(needed, std::max(srv_capacity_ * 2u, 8u));
    D3D12_DESCRIPTOR_HEAP_DESC desc{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, capacity,
                                    D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    Com<ID3D12DescriptorHeap> heap;
    if (FAILED(device_->CreateDescriptorHeap(&desc, IID_PPV_ARGS(heap.put())))) {
        status.add(blocking("RND.TEX.HEAP",
                            "the shader-visible descriptor heap for the level's textures could not "
                            "be created."));
        return status;
    }
    if (srv_heap_) retired_heaps_.emplace_back(std::move(srv_heap_), fence_next_ - 1);
    srv_heap_ = std::move(heap);
    srv_capacity_ = capacity;
    srv_stride_ = device_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    ++srv_generation_;
    refresh_extension_descriptors();
    srv_written_.assign(capacity, 0);
    write_null_srvs();
    write_target_srvs();
    write_lightmap_srv();
    write_volume_srvs();
    write_probe_srv();
    write_cascade_views();
    for (UINT i = 0; i < textures_.size(); ++i) write_texture_srv(i);
    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Texture2D.MipLevels = 1;
    device_->CreateShaderResourceView(default_texture_.get(), &srv, srv_cpu_at(kSrvDefaultTexture));   // null until created
    return status;
}

// A fresh heap's bytes are undefined. Every slot first gets a null view of the type its root-signature
// range declares, so a slot a writer has not reached yet reads zeros rather than a garbage view. This
// does not mark the slot written: the frame check still refuses a range a writer never filled.
void Preview::write_null_srvs() {
    const D3D12_CPU_DESCRIPTOR_HANDLE start = srv_heap_->GetCPUDescriptorHandleForHeapStart();
    for (UINT slot = 0; slot < srv_capacity_; ++slot) {
        const D3D12_CPU_DESCRIPTOR_HANDLE handle{start.ptr + static_cast<SIZE_T>(slot) * srv_stride_};
        if (slot >= kUavCascadeMoments && slot < kUavCascadeScratch + 2) {
            D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
            uav.Format = kCascadeMomentFormat;
            uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2DARRAY;
            uav.Texture2DArray.ArraySize = 1;
            device_->CreateUnorderedAccessView(nullptr, nullptr, &uav, handle);
            continue;
        }
        D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
        srv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        if ((slot >= kSrvLightmapGi && slot <= kSrvAo1)
            || (slot >= kSrvFirstTexture + material_array_base() && slot < kSrvFirstTexture + 2 * material_array_base())) {
            srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
            srv.Texture2DArray.MipLevels = 1;
            srv.Texture2DArray.ArraySize = 1;
        } else if (slot >= kSrvVolumeFirst && slot < kSrvVolumeFirst + kSrvVolumeCount) {
            srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D;
            srv.Texture3D.MipLevels = 1;
        } else if (slot == kSrvCascadeMoments || slot == kSrvCascadeScratch || slot == kSrvCascadeScratch + 1) {
            srv.Format = kCascadeMomentFormat;
            srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
            srv.Texture2DArray.MipLevels = 1;
            srv.Texture2DArray.ArraySize = 1;
        } else if (slot == kSrvCascadeDepth) {
            srv.Format = DXGI_FORMAT_R32_FLOAT;
            srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DMS;
        } else if (slot == kSrvProbeCubes) {
            srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBEARRAY;
            srv.TextureCubeArray.MipLevels = 1;
            srv.TextureCubeArray.NumCubes = 1;
        } else {
            srv.Format = slot == kSrvSceneDepth || slot == kSrvShaftDepth || slot == kSrvCaptureTargets + 4 || slot == kSrvCaptureTargets + 5
                             ? kSceneDepthFormat : DXGI_FORMAT_R8G8B8A8_UNORM;
            srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            srv.Texture2D.MipLevels = 1;
        }
        device_->CreateShaderResourceView(nullptr, &srv, handle);
    }
}

std::string Preview::srv_slot_name(UINT slot) const {
    if (slot >= kSrvFirstTexture) return "material texture " + std::to_string(slot - kSrvFirstTexture);
    if (slot >= kSrvVolumeFirst && slot < kSrvVolumeFirst + kSrvVolumeCount) return "irradiance volume view " + std::to_string(slot - kSrvVolumeFirst);
    switch (slot) {
        case kSrvHdrSource: return "the HDR source (t0 of the resolve)";
        case kSrvDefaultTexture: return "the default texture";
        case kSrvLightmapGi: return "the lightmap GI array (t5)";
        case kSrvDirOcc: return "the sun occlusion map (t10)";
        case kSrvPunOcc: return "the punctual occlusion map (t11)";
        case kSrvAo0: return "the lightmap AO0 map (t17)";
        case kSrvAo1: return "the lightmap AO1 map (t18)";
        case kSrvCascadeMoments: return "the cascade moments (t12)";
        case kSrvCascadeDepth: return "the cascade caster depth";
        case kUavCascadeMoments: return "the cascade moments UAV";
        case kSrvProbeCubes: return "the reflection probe cubes (t13)";
        case kSrvBloomHalf: return "the half-size bloom target";
        case kSrvBloomQuarter: return "the quarter-size bloom target";
        case kSrvBloomScratch: return "the bloom blur scratch";
        case kSrvSceneDepth: return "the scene depth copy (t21)";
        case kSrvShaftDepth: return "the light shafts' depth copy";
        default: break;
    }
    if (slot >= kSrvCascadeScratch && slot < kSrvCascadeScratch + 2) return "a cascade blur scratch view";
    return "a cascade blur scratch UAV";
}

// The texture views extensions do not use, split in half: the Texture2D views, then the Texture2DArray views.
// create_srv_heap sizes the heap so each half holds every texture.
UINT Preview::material_array_base() const noexcept {
    const UINT tail = kSrvFirstTexture + kMaxPreviewExtensions * kExtensionDescriptors;
    return srv_capacity_ > tail ? (srv_capacity_ - tail) / 2 : 0;
}

// The views a batch samples at heap slots kSrvFirstTexture + index (Texture2D) and kSrvFirstTexture +
// material_array_base() + index (Texture2DArray): the texture, or the one-texel default when it never reached the
// GPU. A 2-D texture's array view is its one slice. An array texture's Texture2D view is the default: material_scene
// never binds an array to a Texture2D site.
void Preview::write_texture_srv(UINT index) {
    ID3D12Resource* resource = index < textures_.size() ? textures_[index].get() : nullptr;
    if (resource == nullptr) resource = default_texture_.get();
    const D3D12_RESOURCE_DESC desc = resource != nullptr ? resource->GetDesc() : D3D12_RESOURCE_DESC{};
    ID3D12Resource* flat = desc.DepthOrArraySize > 1 ? default_texture_.get() : resource;
    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.Format = flat != nullptr ? flat->GetDesc().Format : DXGI_FORMAT_R8G8B8A8_UNORM;
    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Texture2D.MipLevels = flat != nullptr ? flat->GetDesc().MipLevels : 1;
    device_->CreateShaderResourceView(flat, &srv, srv_cpu_at(kSrvFirstTexture + index));

    D3D12_SHADER_RESOURCE_VIEW_DESC array{};
    array.Format = resource != nullptr ? desc.Format : DXGI_FORMAT_R8G8B8A8_UNORM;
    array.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
    array.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    array.Texture2DArray.MipLevels = resource != nullptr ? desc.MipLevels : 1;
    array.Texture2DArray.ArraySize = resource != nullptr ? desc.DepthOrArraySize : 1;
    device_->CreateShaderResourceView(resource, &array, srv_cpu_at(kSrvFirstTexture + material_array_base() + index));
}

// ★ A TEXTURE THAT DOES NOT REACH THE GPU MUST NOT LEAVE A HOLE. Its heap slot would otherwise
//   keep whatever the previous level wrote there, and the batches that name it would sample a
//   real texture belonging to something else -- or, worse, an uninitialised descriptor. So the
//   slot is filled with the one-texel default AND every batch that named it is moved to
//   ShadeMode::Missing, which draws the flag rather than a plausible surface.
// Picks up textures the scene gained since the last call, and makes the streamer when the scene has a
// packfile source.
void Preview::start_texture_streaming() {
    const std::size_t count = materials_.textures.size();
    texture_mips_.resize(count, 0);
    texture_inflight_.resize(count, 0);
    texture_texel_bytes_ = 0;
    for (std::size_t i = 0; i < count; ++i) {
        if (i >= textures_.size() || !textures_[i]) {
            texture_mips_[i] = 0;
            continue;
        }
        if (texture_mips_[i] == 0) texture_mips_[i] = materials_.textures[i].mip_count();
        texture_texel_bytes_ += texel_bytes_for_mips(materials_.textures[i], texture_mips_[i]);
    }
    residency_plan_ = plan_texture_residency(live_.mesh(), materials_, batch_geometry_);
    residency_batches_ = live_.mesh().batches.size();
    if (!streamer_ && materials_.packfile_source) {
        if (std::unique_ptr<TextureProvider> reader = materials_.packfile_source->packfile_reader()) {
            streamer_ = std::make_unique<TextureStreamer>(std::move(reader));
        }
    }
    stats_.texture_texel_bytes = texture_texel_bytes_;
}

// ECHO_PROBESAFE_MUTANT arms, the must-fails of probe_safe_tests --warp-capture. Each plants one lifetime error on
// the first cube face that is still invalid when the GPU reaches it: the gated arms hold the queue on a fence nothing
// signals, so WARP cannot have run the list before the error. The run prints what validation reported and ends.
enum class LifetimeMutant { none, heap_in_flight, allocator_reset, release_before_execute, release_in_flight, stale_descriptor };

constexpr std::array<const char*, 6> kLifetimeMutantNames{
    "", "heap_in_flight", "allocator_reset", "release_before_execute", "release_in_flight", "stale_descriptor"};

static LifetimeMutant lifetime_mutant() {
    static const LifetimeMutant arm = [] {
        char*       env = nullptr;
        std::size_t size = 0;
        if (_dupenv_s(&env, &size, "ECHO_PROBESAFE_MUTANT") != 0 || env == nullptr) return LifetimeMutant::none;
        const std::string name = env;
        std::free(env);
        for (std::size_t i = 1; i < kLifetimeMutantNames.size(); ++i)
            if (name == kLifetimeMutantNames[i]) return static_cast<LifetimeMutant>(i);
        return LifetimeMutant::none;
    }();
    return arm;
}

// ECHO_PROBESAFE_PLANT arms, the must-fails of probe_safe_tests --plant. Each plants, on the first cube face, the
// fault a shipped refusal exists for, so that removing the refusal turns the test red.
//   heap_rebuild    the descriptor heap is replaced while residency is frozen: the capture stops with BAKE.PROBE.HEAP
//   unwritten_slot  the last bound view slot is marked never written: the frame refuses with RND.FRAME.SLOTS
// How long a capture frame waits for the pipeline compiler: ECHO_PSO_WAIT_SECONDS, else 600 s. A cold driver cache
// under GPU-based validation compiles the forward pixel shader for minutes.
static std::chrono::seconds pipeline_wait_limit() {
    static const std::chrono::seconds limit = [] {
        char        text[16]{};
        const DWORD n = GetEnvironmentVariableA("ECHO_PSO_WAIT_SECONDS", text, sizeof text);
        const long  seconds = n > 0 && n < sizeof text ? std::strtol(text, nullptr, 10) : 0;
        return std::chrono::seconds(seconds > 0 ? seconds : 600);
    }();
    return limit;
}

enum class CapturePlant { none, heap_rebuild, unwritten_slot };

static CapturePlant capture_plant() {
    static const CapturePlant arm = [] {
        char*       env = nullptr;
        std::size_t size = 0;
        if (_dupenv_s(&env, &size, "ECHO_PROBESAFE_PLANT") != 0 || env == nullptr) return CapturePlant::none;
        const std::string name = env;
        std::free(env);
        if (name == "heap_rebuild") return CapturePlant::heap_rebuild;
        if (name == "unwritten_slot") return CapturePlant::unwritten_slot;
        return CapturePlant::none;
    }();
    return arm;
}

// ECHO_PROBESAFE_PLANT=stream_heap_fail, probe_safe_tests --warp-viewport-heap-fail: every view-heap rebuild after
// a texture resize fails, as on E_OUTOFMEMORY. Read on each rebuild, so the test arms it once its preview is open.
static bool stream_heap_plant() {
    char        text[32]{};
    const DWORD n = GetEnvironmentVariableA("ECHO_PROBESAFE_PLANT", text, sizeof text);
    return n > 0 && n < sizeof text && std::string(text) == "stream_heap_fail";
}

static u32 report_lifetime_mutant(ID3D12Device* device, LifetimeMutant arm, const char* when) {
    const u32 errors = report_validation_messages(device);
    std::fprintf(stderr, "probesafe mutant %s: %u validation error(s) %s\n", kLifetimeMutantNames[static_cast<std::size_t>(arm)],
                 errors, when);
    std::fflush(stderr);
    return errors;
}

// Exit 70: validation caught the planted error; 71: it did not.
static void end_lifetime_mutant_run(u32 errors) {
    std::fflush(nullptr);
    TerminateProcess(GetCurrentProcess(), errors > 0 ? 70u : 71u);
}

// The texture at `index` rebuilt with its `mips` smallest levels: the levels it keeps are copied GPU
// to GPU from the current resource, `fresh` (largest first, the levels above the current top) goes
// through an upload heap. The old resource retires at this frame's fence.
bool Preview::resize_texture(ID3D12GraphicsCommandList* list, u32 index, u32 mips,
                             const std::vector<std::vector<u8>>* fresh) {
    Tracked&             old = textures_[index];
    const TextureUpload& upload = materials_.textures[index];
    const u32            current = texture_mips_[index];
    const u32            total = upload.total_mips;
    if (mips == 0 || mips > total || mips > kMaxTextureMips || current == 0 || current > total) return false;
    const u32 top = total - mips;
    const u32 old_top = total - current;
    const u32 fresh_count = mips > current ? mips - current : 0;
    if (fresh_count > 0 && (fresh == nullptr || fresh->size() != fresh_count)) return false;

    D3D12_RESOURCE_DESC desc = texture2d_desc(static_cast<DXGI_FORMAT>(upload.dxgi_format),
                                              std::max(1u, upload.full_width >> top),
                                              std::max(1u, upload.full_height >> top), D3D12_RESOURCE_FLAG_NONE);
    desc.MipLevels = static_cast<UINT16>(mips);
    Tracked next;
    if (FAILED(create_committed(device_.get(), D3D12_HEAP_TYPE_DEFAULT, desc, D3D12_RESOURCE_STATE_COPY_DEST,
                                nullptr, next))) {
        return false;
    }
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprints[kMaxTextureMips];
    UINT   row_counts[kMaxTextureMips];
    UINT64 row_bytes[kMaxTextureMips];
    UINT64 needed = 0;
    device_->GetCopyableFootprints(&desc, 0, mips, 0, footprints, row_counts, row_bytes, &needed);

    if (fresh_count > 0) {
        const UINT64 staged = footprints[fresh_count - 1].Offset
                              + static_cast<UINT64>(footprints[fresh_count - 1].Footprint.RowPitch) * row_counts[fresh_count - 1];
        Tracked     staging;
        u8*         mapped = nullptr;
        D3D12_RANGE no_read{0, 0};
        if (FAILED(create_committed(device_.get(), D3D12_HEAP_TYPE_UPLOAD, buffer_desc(staged, D3D12_RESOURCE_FLAG_NONE),
                                    D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, staging))
            || FAILED(staging.resource->Map(0, &no_read, reinterpret_cast<void**>(&mapped)))) {
            return false;
        }
        for (u32 level = 0; level < fresh_count; ++level) {
            const std::vector<u8>& bytes = (*fresh)[level];
            if (bytes.size() < row_bytes[level] * row_counts[level]) {
                staging.resource->Unmap(0, nullptr);
                return false;
            }
            for (UINT row = 0; row < row_counts[level]; ++row) {
                std::memcpy(mapped + footprints[level].Offset + static_cast<UINT64>(row) * footprints[level].Footprint.RowPitch,
                            bytes.data() + static_cast<UINT64>(row) * row_bytes[level],
                            static_cast<std::size_t>(row_bytes[level]));
            }
        }
        staging.resource->Unmap(0, nullptr);
        for (u32 level = 0; level < fresh_count; ++level) {
            D3D12_TEXTURE_COPY_LOCATION dst{};
            dst.pResource = next.get();
            dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            dst.SubresourceIndex = level;
            D3D12_TEXTURE_COPY_LOCATION src{};
            src.pResource = staging.get();
            src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            src.PlacedFootprint = footprints[level];
            list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        }
        retired_.emplace_back(std::move(staging), fence_next_);
    }
    old.barrier(list, D3D12_RESOURCE_STATE_COPY_SOURCE);
    for (u32 level = fresh_count; level < mips; ++level) {
        D3D12_TEXTURE_COPY_LOCATION dst{};
        dst.pResource = next.get();
        dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        dst.SubresourceIndex = level;
        D3D12_TEXTURE_COPY_LOCATION src{};
        src.pResource = old.get();
        src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        src.SubresourceIndex = top + level - old_top;
        list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    }
    next.barrier(list, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);

    const D3D12_RESOURCE_DESC old_desc = old.get()->GetDesc();
    UINT64 old_needed = 0;
    device_->GetCopyableFootprints(&old_desc, 0, old_desc.MipLevels, 0, nullptr, nullptr, nullptr, &old_needed);
    texture_bytes_ = texture_bytes_ - std::min<u64>(texture_bytes_, old_needed) + needed;
    texture_texel_bytes_ = texture_texel_bytes_ - std::min(texture_texel_bytes_, texel_bytes_for_mips(upload, current))
                           + texel_bytes_for_mips(upload, mips);
    retired_.emplace_back(std::move(old), fence_next_);
    textures_[index] = std::move(next);
    texture_mips_[index] = mips;
    return true;
}

// ECHO_STREAM_SETTLE, the must-fails of preview_tests --live-stream: set, a presented frame waits for its texture
// reads as a capture does, which is the stall the live check exists to catch. Set to "full", every presented
// frame also asks for every streamed texture's full chain, as a viewport that loads instead of streaming would:
// the first frame reads and uploads them all on the render thread.
enum class StreamSettle { off, every_frame, full_chain };
static StreamSettle stream_settle_mutant() {
    static const StreamSettle value = [] {
        char*       env = nullptr;
        std::size_t size = 0;
        if (_dupenv_s(&env, &size, "ECHO_STREAM_SETTLE") != 0 || env == nullptr) return StreamSettle::off;
        const bool full = std::strcmp(env, "full") == 0;
        std::free(env);
        return full ? StreamSettle::full_chain : StreamSettle::every_frame;
    }();
    return value;
}

std::vector<u32> Preview::textures_worn_by(std::span<const std::size_t> batches) const {
    std::vector<u32> out;
    const auto add = [&](u32 texture) {
        if (texture < materials_.textures.size() && std::ranges::find(out, texture) == out.end()) out.push_back(texture);
    };
    for (const std::size_t b : batches) {
        if (b < materials_.batch_texture.size()) add(materials_.batch_texture[b]);
        if (b < materials_.batch_emissive_texture.size()) add(materials_.batch_emissive_texture[b]);
        if (b < materials_.batch_pass.size())
            for (const u32 map : materials_.batch_pass[b].maps) add(map);
    }
    return out;
}

// The engine's residency rule for this frame's camera: reads for what it raises go to the streamer,
// and finished reads and drops are applied in this frame's list, ahead of every draw.
Status Preview::stream_textures(ID3D12GraphicsCommandList* list, const ResidencyView& view, bool settle, bool full_chain) {
    Status status;
    ++stats_.stream_frames;
    if (texture_mips_.size() != materials_.textures.size() || residency_batches_ != live_.mesh().batches.size()) {
        start_texture_streaming();
    }
    if (!streamer_) return status;

    std::vector<u32> target;
    if (picture_textures_) {
        constexpr u32 kPictureMips = 10;   // 512 texels across, on a picture of 256 pixels
        target = texture_mips_;
        for (const u32 t : *picture_textures_) target[t] = std::max(target[t], std::min(kPictureMips, materials_.textures[t].total_mips));
    } else {
        target = resident_mips_for(residency_plan_, live_.mesh(), {&view, 1}, texture_mips_);
    }
    // A texture extend_library created this frame has a resource but no texels on the GPU yet, and
    // record_library_uploads copies exactly its uploaded levels into the resource's current desc. A
    // raise or a drop before that copy would rebuild it from an empty resource and hand the upload a
    // chain its levels do not describe.
    std::vector<bool> awaiting_upload(target.size(), false);
    for (const u32 t : pending_textures_) {
        if (t < awaiting_upload.size()) awaiting_upload[t] = true;
    }
    if (full_chain) {
        for (u32 t = 0; t < target.size(); ++t) {
            if (residency_plan_.streams[t]) target[t] = materials_.textures[t].total_mips;
        }
    }
    for (u32 t = 0; t < target.size(); ++t) {
        if (!residency_plan_.streams[t] || !textures_[t] || texture_inflight_[t] != 0 || awaiting_upload[t]) continue;
        const u32 current = texture_mips_[t];
        if (target[t] <= current) continue;
        const TextureUpload& upload = materials_.textures[t];
        const u32            total = upload.total_mips;
        TextureStreamer::Request request{t, target[t], {}};
        for (u32 level = total - target[t]; level < total - current && level < upload.streamable.size(); ++level) {
            request.levels.push_back(upload.streamable[level]);
        }
        if (request.levels.size() != target[t] - current) continue;
        texture_inflight_[t] = target[t];
        streamer_->submit(std::move(request));
    }
    if (settle) streamer_->wait_idle(std::chrono::seconds(60));

    // The frame of a placed, copied or deleted object is the editor's longest already.
    if (std::exchange(rest_streaming_, rest_streaming_ > 0 ? rest_streaming_ - 1 : 0) > 0 && !settle) return status;

    // While one long frame runs, a map's reads pile up; the next frames share them, so none of those is long too.
    constexpr std::chrono::milliseconds kInstallTime{6};
    const auto                          install_until = std::chrono::steady_clock::now() + kInstallTime;
    bool                                replaced = false;
    while (settle || std::chrono::steady_clock::now() < install_until) {
        const std::optional<TextureStreamer::Result> result = streamer_->take_finished();
        if (!result) break;
        const u32 t = result->texture;
        if (t >= texture_inflight_.size()) continue;
        texture_inflight_[t] = 0;
        // A read is for the levels directly above the count resident when it was asked, and no drop
        // touches a texture while its read is out.
        if (!result->ok || !textures_[t] || awaiting_upload[t] || result->mips - result->levels.size() != texture_mips_[t]
            || !resize_texture(list, t, result->mips, &result->levels)) {
            ++stats_.texture_stream_failures;
            continue;
        }
        ++stats_.texture_mip_raises;
        replaced = true;
    }
    for (u32 t = 0; t < target.size(); ++t) {
        if (texture_inflight_[t] != 0 || !textures_[t] || awaiting_upload[t] || target[t] >= texture_mips_[t]) continue;
        if (resize_texture(list, t, target[t], nullptr)) {
            ++stats_.texture_mip_drops;
            replaced = true;
        }
        if (!settle && std::chrono::steady_clock::now() >= install_until) break;
    }
    stats_.texture_bytes = texture_bytes_;
    stats_.texture_texel_bytes = texture_texel_bytes_;
    stats_.texture_stream_reads = streamer_->bytes_read();
    if (!replaced) return status;
    // resize_texture retired the old resources at this frame's fence. If the rebuild fails, the live heap still
    // views them, and they are freed once that fence passes, so no frame may draw through this heap again.
    if (stream_heap_plant()) {
        status.add(blocking("RND.TEX.HEAP", "planted (stream_heap_fail): the texture view heap could not be rebuilt."));
    } else {
        status = create_srv_heap(static_cast<UINT>(textures_.size()), true);
    }
    if (!status.ok()) views_stale_ = true;
    return status;
}

void Preview::abandon_texture(std::size_t index) {
    retired_.emplace_back(std::move(textures_[index]), fence_next_);   // a frame in flight may still sample it
    write_texture_srv(static_cast<UINT>(index));
    std::erase(pending_textures_, static_cast<u32>(index));
    for (std::size_t b = 0; b < materials_.batch_texture.size(); ++b) {
        if (materials_.batch_texture[b] != index) continue;
        materials_.batch_texture[b] = MaterialScene::kNoTexture;
        materials_.batch_mode[b] = ShadeMode::Missing;
        if (materials_.batches_textured > 0) --materials_.batches_textured;
        ++materials_.batches_missing;
    }
    for (u32& emissive : materials_.batch_emissive_texture) {
        if (emissive == index) emissive = MaterialScene::kNoTexture;
    }
    for (BatchPass& pass : materials_.batch_pass) {
        for (u32& map : pass.maps) {
            if (map == index) map = MaterialScene::kNoTexture;
        }
    }
    count_law_batches();
}

u32 Preview::blend_pso_key(const BatchPass& pass) {
    return u32{pass.blend_mode} | (pass.material_type == 3 ? 0x10000u : 0u);
}

Preview::ForwardPsoRequest Preview::blend_pso_request(const BatchPass& pass, ForwardPso& out) const {
    // Past the engine switch's last case the engine keeps its defaults: blending off.
    const codecs::EngineBlendState state = codecs::engine_blend_state(pass.blend_mode).value_or(codecs::EngineBlendState{});
    ForwardPsoRequest request{&out, forward_desc_, false};
    request.desc.BlendState.RenderTarget[0] = engine_blend_desc(state);
    request.dual_source = state.enable && (state.src == codecs::kEngineBlendSrc1Color || state.dst == codecs::kEngineBlendSrc1Color);
    if (pass.material_type == 3) request.desc.DepthStencilState.DepthFunc = kDepthFailFunc;
    return request;
}

ID3D12PipelineState* Preview::blend_pso(const BatchPass& pass, u32 chunk) {
    auto [it, created] = blend_psos_.try_emplace(blend_pso_key(pass));
    if (created) {   // a failed create stays empty rather than retrying per frame
        const ForwardPsoRequest request = blend_pso_request(pass, it->second);
        make_forward_psos({&request, 1});
        if (!it->second.generic) ++blend_pso_failures_;
    }
    return forward_pso(it->second, chunk);
}

// Every pipeline state the level's passes draw with, made before its first frame: the generic ones in
// parallel, and the program chunks queued at load, the opaque pass's first.
void Preview::prepare_blend_psos() {
    std::vector<ForwardPsoRequest> requests;
    for (const BatchPass& pass : materials_.batch_pass) {
        if (!draws_blended(pass)) continue;
        auto [it, created] = blend_psos_.try_emplace(blend_pso_key(pass));
        if (created) requests.push_back(blend_pso_request(pass, it->second));
    }
    make_forward_psos(requests);
    for (const ForwardPsoRequest& r : requests) {
        if (!r.out->generic) ++blend_pso_failures_;
    }
    for (const BatchPass& pass : materials_.batch_pass) {
        const u32 chunk = program_chunk(pass);
        if (chunk != kNoChunk && !draws_blended(pass)) request_chunk(pso_forward_, chunk);
    }
    for (const BatchPass& pass : materials_.batch_pass) {
        const u32 chunk = program_chunk(pass);
        if (chunk == kNoChunk) continue;
        if (draws_blended(pass)) request_chunk(blend_psos_.at(blend_pso_key(pass)), chunk);
        if (bucket_of(pass) == Bucket::AlphaTested) {
            request_chunk(pso_depth_clip_, chunk);
            request_chunk(pso_cascade_clip_, chunk);
        }
    }
}

// The generic pipeline states compile now, each on its own thread so they never queue behind the chunks
// already compiling. A generic state the device refuses leaves its ForwardPso empty, and no chunk of it
// is ever requested.
// WARP validation runs only (ECHO_D3D12_WARP=1 and ECHO_D3D12_VALIDATION_SHADING=flat): WARP never finishes the
// full forward shader, and those runs check bindings, lifetimes and barriers, not shading. Never on hardware.
static bool validation_flat_shading() {
    static const bool flat = [] {
        char        text[16]{};
        const DWORD n = GetEnvironmentVariableA("ECHO_D3D12_VALIDATION_SHADING", text, sizeof text);
        return d3d12_use_warp() && n > 0 && n < sizeof text && std::strcmp(text, "flat") == 0;
    }();
    return flat;
}

// A bind is microseconds unless a layer compiles at bind time, as guarded GBV does when it cannot front-load: then
// minutes go by inside a command-list call with no compile counted, so a slow one is named.
// PIX-style events and markers (metadata 0: a wide string). DRED keeps their text as breadcrumb contexts, so a
// device-lost log names the pass and the batch that was in flight. Hashes and indices only: no user text.
static void gpu_event_begin(ID3D12GraphicsCommandList* list, std::string_view name) {
    wchar_t           text[64];
    const std::size_t n = std::min(name.size(), std::size(text) - 1);
    for (std::size_t i = 0; i < n; ++i) text[i] = static_cast<wchar_t>(name[i]);
    text[n] = L'\0';
    list->BeginEvent(0, text, static_cast<UINT>((n + 1) * sizeof(wchar_t)));
}

static void gpu_marker_batch(ID3D12GraphicsCommandList* list, std::size_t index, const MeshScene& mesh) {
    const MeshBatch& batch = mesh.batches[index];
    const u32 placement = batch.first_instance < mesh.instances.size() ? mesh.instances[batch.first_instance].pad : ~0u;
    wchar_t   text[192];
    const int n = swprintf_s(text, L"batch %zu material %016llx shaderset %u model %016llx mesh row %u placement %u",
                             index, static_cast<unsigned long long>(batch.material), batch.shaderset_index,
                             static_cast<unsigned long long>(batch.model_asset), batch.mesh_row, placement);
    if (n > 0) list->SetMarker(0, text, static_cast<UINT>((n + 1) * sizeof(wchar_t)));
}

static void set_pipeline_state(ID3D12GraphicsCommandList* list, ID3D12PipelineState* pso) {
    const auto started = std::chrono::steady_clock::now();
    list->SetPipelineState(pso);
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
    if (ms >= 100.0) {
        std::fprintf(stderr, "pso-bind: SetPipelineState took %.0f ms on the calling thread, a shader compile at bind time\n", ms);
        std::fflush(stderr);
    }
}

static D3D12_SHADER_BYTECODE validation_colour_ps(bool dual_source) {
    return dual_source ? D3D12_SHADER_BYTECODE{kSceneValidationColourDualPs, sizeof kSceneValidationColourDualPs}
                       : D3D12_SHADER_BYTECODE{kSceneValidationColourPs, sizeof kSceneValidationColourPs};
}

// ps_depth_clip reproduces shade_forward's discards for a pass that takes none of these branches; a pass
// that does clips on its own terms, so it keeps the forward shader.
static bool clips_like_base_colour(const BatchPass& pass) {
    return pass.backdrop == nullptr && !pass.lit_backdrop && pass.program == nullptr && pass.shader_program == nullptr
           && pass.fx == nullptr;
}

void Preview::make_forward_psos(std::span<const ForwardPsoRequest> requests) {
    // These compile on the calling thread, outside the pipeline compiler: the heartbeat must still see them.
    const gpusafe::PhaseScope phase("pso-compile: forward shader, synchronous");
    gpusafe::Progress&        progress = gpusafe::progress();
    progress.pso_submitted += requests.size();
    const auto create_generic = [this, &progress](const ForwardPsoRequest& r) {
        ++progress.pso_compiling;
        const auto started = std::chrono::steady_clock::now();
        *r.out = ForwardPso{};
        r.out->desc = r.desc;
        r.out->dual_source = r.dual_source;
        D3D12_GRAPHICS_PIPELINE_STATE_DESC desc = r.desc;
        desc.PS = r.dual_source ? D3D12_SHADER_BYTECODE{kSceneGenericDualSourcePs, sizeof kSceneGenericDualSourcePs}
                                : D3D12_SHADER_BYTECODE{kSceneGenericPs, sizeof kSceneGenericPs};
        if (validation_flat_shading()) desc.PS = validation_colour_ps(r.dual_source);
        const HRESULT hr = device_->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(r.out->generic.put()));
        --progress.pso_compiling;
        ++progress.pso_finished;
        std::fprintf(stderr, "pso-compile: forward pipeline (synchronous) %s in %.0f ms\n", SUCCEEDED(hr) ? "compiled" : "FAILED",
                     std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count());
        std::fflush(stderr);
    };
    if (requests.size() == 1 || pipeline_workers() == 1) {
        for (const ForwardPsoRequest& r : requests) create_generic(r);
    } else {
        std::vector<std::jthread> threads;
        threads.reserve(requests.size());
        for (const ForwardPsoRequest& r : requests) threads.emplace_back(create_generic, std::cref(r));
    }
}

// A chunk compiles only once a batch of its programs wants this state: most states draw no program.
void Preview::request_chunk(ForwardPso& pso, u32 chunk) {
    ForwardPso::Chunk& c = pso.chunks[chunk];
    if (c.requested || !pso.generic || !program_chunks_wanted()) return;
    c.requested = true;
    D3D12_GRAPHICS_PIPELINE_STATE_DESC desc = pso.desc;
    desc.PS = pso.dual_source ? kSceneProgramChunkDualPs[chunk] : kSceneProgramChunkPs[chunk];
    if (validation_flat_shading()) desc.PS = validation_colour_ps(pso.dual_source);
    c.job = pipelines_->submit(desc);
}

static_assert(std::size(kSceneProgramChunkPs) == kShaderProgramChunks && std::size(kSceneProgramChunkDualPs) == kShaderProgramChunks,
              "CMakeLists.txt echo_program_chunks and gen_shader_programs.py CHUNKS differ");

u32 Preview::program_chunk(const BatchPass& pass) {
    const ShaderProgram* program = pass.shader_program;
    return program != nullptr ? program->id % kShaderProgramChunks : kNoChunk;
}

// Collects a finished chunk. A chunk the device refused leaves the generic shader drawing its programs,
// counted in pipeline_failures.
ID3D12PipelineState* Preview::forward_pso(ForwardPso& pso, u32 chunk) {
    if (chunk == kNoChunk) return pso.generic.get();
    request_chunk(pso, chunk);
    ForwardPso::Chunk& c = pso.chunks[chunk];
    if (c.job && c.job->done.load(std::memory_order_acquire)) {
        if (FAILED(c.job->hr)) ++pipeline_failures_;
        else c.pso = std::move(c.job->pso);
        c.job.reset();
    }
    if (frame_full_pipelines_ && c.pso) return c.pso.get();
    if (c.pso || c.job) frame_stand_in_ = true;
    return pso.generic.get();
}

// translucent_layer: the .y replay of a translucent draw (ps_draw_id_translucent); else the .x replay.
ID3D12PipelineState* Preview::draw_id_pso(const BatchPass& pass, bool translucent_layer) {
    const bool depth_fail = pass.material_type == 3;
    Com<ID3D12PipelineState>& pso = draw_id_psos_[depth_fail ? 1 : 0][translucent_layer ? 1 : 0];
    if (pso) return pso.get();
    D3D12_GRAPHICS_PIPELINE_STATE_DESC desc = forward_desc_;
    desc.PS = translucent_layer ? D3D12_SHADER_BYTECODE{kSceneDrawIdTranslucentPs, sizeof kSceneDrawIdTranslucentPs}
                                : D3D12_SHADER_BYTECODE{kSceneDrawIdPs, sizeof kSceneDrawIdPs};
    desc.RTVFormats[0] = kDrawIdFormat;
    desc.BlendState.AlphaToCoverageEnable = FALSE;
    const auto channel = static_cast<UINT8>(translucent_layer ? D3D12_COLOR_WRITE_ENABLE_GREEN : D3D12_COLOR_WRITE_ENABLE_RED);
    desc.BlendState.RenderTarget[0] = D3D12_RENDER_TARGET_BLEND_DESC{FALSE, FALSE, D3D12_BLEND_ONE, D3D12_BLEND_ZERO, D3D12_BLEND_OP_ADD,
                                                                     D3D12_BLEND_ONE, D3D12_BLEND_ZERO, D3D12_BLEND_OP_ADD,
                                                                     D3D12_LOGIC_OP_NOOP, channel};
    if (depth_fail) desc.DepthStencilState.DepthFunc = kDepthFailFunc;
    if (FAILED(dx::create_pipeline(device_, "draw-id", &desc, IID_PPV_ARGS(pso.put())))) return nullptr;
    return pso.get();
}

// The law's batch counters, recounted from its tables.
void Preview::count_law_batches() {
    MaterialScene& m = materials_;
    m.batches_emissive = m.batches_emissive_mapped = m.batches_emissive_unmapped = 0;
    m.batches_emissive_vertex_colour = m.batches_transparent = m.batches_rim = m.batches_rim1 = 0;
    for (const BatchPass& pass : m.batch_pass) {
        m.batches_rim += pass.maps[kPassMapRim0] != MaterialScene::kNoTexture ? 1u : 0u;
        m.batches_rim1 += pass.maps[kPassMapRim1] != MaterialScene::kNoTexture ? 1u : 0u;
    }
    for (std::size_t b = 0; b < m.batch_law.size(); ++b) {
        if ((m.batch_law[b].flags & codecs::kLawHasEmissive) != 0u) {
            ++m.batches_emissive;
            if ((m.batch_law[b].flags & codecs::kLawVertexColour) != 0u) ++m.batches_emissive_vertex_colour;
            ++(m.batch_emissive_texture[b] == MaterialScene::kNoTexture ? m.batches_emissive_unmapped
                                                                         : m.batches_emissive_mapped);
        }
        if (b < m.batch_pass.size() && codecs::material_type_is_transparent(m.batch_pass[b].material_type)) {
            ++m.batches_transparent;
        }
    }
}

// True once both queues have finished everything submitted, or the device is gone. Waits while the fences
// move; gives up only when they stall, and then nothing may be freed.
bool Preview::drain_for_release() {
    const auto settled = [](ID3D12Fence* fence, u64 last, HANDLE event) {
        return fence == nullptr || last == 0 || echo::gpusafe::wait_fence(fence, last, event) != echo::gpusafe::FenceWait::Stalled;
    };
    return settled(fence_.get(), fence_next_ - 1, fence_event_) && settled(upload_fence_.get(), upload_fence_next_ - 1, upload_event_);
}

// 1 once every submission so far has completed (UINT64_MAX after a device removal counts), else 0.
echo::gpusafe::GpuParking::Completed Preview::release_progress() const {
    using Completed = echo::gpusafe::GpuParking::Completed;
    const Completed main = fence_ ? echo::gpusafe::fence_progress(fence_.get()) : Completed{};
    const Completed upload = upload_fence_ ? echo::gpusafe::fence_progress(upload_fence_.get()) : Completed{};
    const u64       main_last = fence_next_ - 1, upload_last = upload_fence_next_ - 1;
    return [main, upload, main_last, upload_last]() -> UINT64 {
        return (!main || main() >= main_last) && (!upload || upload() >= upload_last) ? 1 : 0;
    };
}

Preview::~Preview() {
    drop_staged(staged_gi_);   // their recorded copies may still run on the upload queue
    drop_staged(staged_probes_);
    pipelines_.reset();
    if (device_) {
        const Status drained = wait_for_gpu();
        (void)drained;   // teardown: a device that will not drain is being destroyed anyway
    }
    if (upload_event_ != nullptr) CloseHandle(upload_event_);
    if (texture_staging_cpu_ != nullptr && texture_staging_) {
        texture_staging_.resource->Unmap(0, nullptr);
        texture_staging_cpu_ = nullptr;
    }
    if (constant_cpu_ != nullptr && constant_buffer_) {
        constant_buffer_.resource->Unmap(0, nullptr);
        constant_cpu_ = nullptr;
    }
    if (fence_event_ != nullptr) CloseHandle(fence_event_);
}

Status Preview::init(const PreviewOptions& options) {
    options_ = options;
    frames_in_flight_ = std::clamp(options.frames_in_flight, 1u, kMaxFramesInFlight);
    stages_.assign(stage_template().begin(), stage_template().end());

    Status status = create_device();
    if (!status.ok()) return status;
    status = create_pipelines();
    if (!status.ok()) return status;
    status = create_static_geometry();
    if (!status.ok()) return status;

    char*       no_game_ui = nullptr;
    std::size_t no_game_ui_size = 0;
    if (_dupenv_s(&no_game_ui, &no_game_ui_size, "ECHO_NO_GAME_UI") == 0 && no_game_ui != nullptr) {
        game_ui_forced_off_ = std::string_view(no_game_ui) == "1";
        std::free(no_game_ui);
    }
    game_ui_ = !game_ui_forced_off_;
    std::size_t receiver_markers_env = 0;
    receiver_markers_drawn_ = getenv_s(&receiver_markers_env, nullptr, 0, "ECHO_PREVIEW_RECEIVER_MARKERS") == 0 && receiver_markers_env != 0;
    std::size_t pass_maps_off_env = 0;
    canvas_pass_maps_off_ = getenv_s(&pass_maps_off_env, nullptr, 0, "ECHO_PREVIEW_CANVAS_PASS_MAPS_OFF") == 0 && pass_maps_off_env != 0;
    std::size_t prepass_clip_off_env = 0;
    prepass_canvas_clip_off_ = getenv_s(&prepass_clip_off_env, nullptr, 0, "ECHO_PREVIEW_PREPASS_CANVAS_CLIP_OFF") == 0 && prepass_clip_off_env != 0;
    occlusion_probe_ = add_extension(make_occlusion_probe(*this), false);
    canvas_raster_ = add_extension(make_canvas_raster(*this), true);
    // Not under the kill switch: with Game UI off it still covers the screens' placeholder textures.
    canvas_bind_ = add_extension(make_canvas_bind(*this), false);
    return status;
}

Status Preview::create_device() {
    Status status;
    UINT   factory_flags = 0;
    const bool validate = d3d12_enable_validation();
    if (validate) factory_flags |= DXGI_CREATE_FACTORY_DEBUG;
    if (options_.debug_layer && !validate) {
        Com<ID3D12Debug> debug;
        if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(debug.put())))) {
            debug->EnableDebugLayer();
            factory_flags |= DXGI_CREATE_FACTORY_DEBUG;
        }
    }

    HRESULT hr = CreateDXGIFactory2(factory_flags, IID_PPV_ARGS(factory_.put()));
    if (FAILED(hr)) {
        status.add(hr_blocking("RND.DEVICE.FACTORY", "CreateDXGIFactory2", hr));
        return status;
    }

    echo::gpusafe::hold_for_process();
    echo::gpusafe::enable_dred();   // every device this process makes: viewport, capture, Content
    if (d3d12_use_warp() || options_.warp) {
        hr = create_warp_device(factory_.get(), device_.put());
        if (FAILED(hr)) {
            status.add(hr_blocking("RND.DEVICE.WARP", "D3D12CreateDevice on the WARP adapter", hr));
            return status;
        }
        adapter_name_ = "Microsoft Basic Render Driver (WARP)";
        std::fprintf(stderr, "gpu: D3D12 device on WARP (%s), validation %s\n", options_.warp ? "after failed rebuilds" : "ECHO_D3D12_WARP",
                     validate ? "on" : "off");
    }
    for (UINT i = 0; !device_; ++i) {
        Com<IDXGIAdapter1> adapter;
        if (factory_->EnumAdapterByGpuPreference(i, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE,
                                                 IID_PPV_ARGS(adapter.put())) == DXGI_ERROR_NOT_FOUND) {
            break;
        }
        DXGI_ADAPTER_DESC1 desc{};
        adapter->GetDesc1(&desc);
        if ((desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0) continue;
        if (FAILED(D3D12CreateDevice(adapter.get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(device_.put())))) {
            continue;
        }
        if (!guard_validated_shaders(device_.get())) {
            device_.reset();
            status.add(blocking("RND.DEVICE.GBV", "GPU-based validation is on but its guarded mode could not be set, so a bad "
                                                "shader access would still reach the graphics card. The device was not used."));
            return status;
        }
        std::fprintf(stderr, "gpu: D3D12 device on %ls, DRED breadcrumbs %s\n", desc.Description,
                     echo::gpusafe::dred_active(device_.get()) ? "on" : "OFF");
        const int needed = WideCharToMultiByte(CP_UTF8, 0, desc.Description, -1, nullptr, 0, nullptr, nullptr);
        if (needed > 1) {
            adapter_name_.resize(static_cast<std::size_t>(needed) - 1);
            WideCharToMultiByte(CP_UTF8, 0, desc.Description, -1, adapter_name_.data(), needed, nullptr, nullptr);
        }
        break;
    }
    if (!device_) {
        status.add(blocking("RND.DEVICE.NONE",
                            "no Direct3D 12 feature-level 12_0 adapter was found. The preview "
                            "viewport needs one; every other part of the editor works without it."));
        return status;
    }

    D3D12_COMMAND_QUEUE_DESC queue_desc{};
    queue_desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    hr = device_->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(queue_.put()));
    if (FAILED(hr)) {
        status.add(hr_blocking("RND.DEVICE.QUEUE", "CreateCommandQueue", hr));
        return status;
    }
    if (options_.debug_layer || validate) {
        // The layer talks to the debugger, not to a caller. Holding its queue is what turns "no
        // validation errors" from a hope into a number PreviewStats publishes.
        device_->QueryInterface(IID_PPV_ARGS(info_queue_.put()));
    }
    queue_->GetTimestampFrequency(&timestamp_frequency_);
    if (timestamp_frequency_ == 0) timestamp_frequency_ = 1;

    for (UINT i = 0; i < frames_in_flight_; ++i) {
        hr = device_->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                             IID_PPV_ARGS(frames_[i].allocator.put()));
        if (FAILED(hr)) {
            status.add(hr_blocking("RND.DEVICE.ALLOCATOR", "CreateCommandAllocator", hr));
            return status;
        }
    }
    hr = device_->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, frames_[0].allocator.get(),
                                    nullptr, IID_PPV_ARGS(list_.put()));
    if (FAILED(hr)) {
        status.add(hr_blocking("RND.DEVICE.LIST", "CreateCommandList", hr));
        return status;
    }
    list_->Close();
    // Every preview (viewport, capture, Content) shares the adapter's one device, so a device-lost log lists all
    // their command lists; the names say which preview each belongs to.
    static std::atomic<unsigned> previews_made{0};
    instance_id_ = ++previews_made;
    const std::wstring preview_name = L"preview " + std::to_wstring(instance_id_);
    queue_->SetName((preview_name + L" frame queue").c_str());
    list_->SetName((preview_name + L" frame list").c_str());

    hr = device_->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(fence_.put()));
    if (FAILED(hr)) {
        status.add(hr_blocking("RND.DEVICE.FENCE", "CreateFence", hr));
        return status;
    }
    fence_event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (fence_event_ == nullptr) {
        status.add(blocking("RND.DEVICE.EVENT", "CreateEventW returned null; the renderer cannot "
                                                "wait on the GPU without it."));
        return status;
    }

    D3D12_DESCRIPTOR_HEAP_DESC rtv_desc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, kRtvCaptureFirst + 5, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
    D3D12_DESCRIPTOR_HEAP_DESC dsv_desc{D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 3, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
    if (FAILED(device_->CreateDescriptorHeap(&rtv_desc, IID_PPV_ARGS(rtv_heap_.put())))
        || FAILED(device_->CreateDescriptorHeap(&dsv_desc, IID_PPV_ARGS(dsv_heap_.put())))) {
        status.add(blocking("RND.DEVICE.HEAPS", "a descriptor heap could not be created."));
        return status;
    }
    rtv_stride_ = device_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    status = create_srv_heap(0);
    if (!status.ok()) return status;

    D3D12_QUERY_HEAP_DESC query_desc{};
    query_desc.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
    query_desc.Count = kTimestampsPerFrame * kMaxFramesInFlight;
    if (FAILED(device_->CreateQueryHeap(&query_desc, IID_PPV_ARGS(query_heap_.put())))) {
        status.add(blocking("RND.DEVICE.QUERYHEAP",
                            "the timestamp query heap could not be created; per-stage GPU cost is "
                            "the only way this renderer's frame budget is measured rather than "
                            "assumed."));
        return status;
    }
    hr = create_committed(device_.get(), D3D12_HEAP_TYPE_READBACK,
                          buffer_desc(sizeof(u64) * kTimestampsPerFrame * kMaxFramesInFlight,
                                      D3D12_RESOURCE_FLAG_NONE),
                          D3D12_RESOURCE_STATE_COPY_DEST, nullptr, query_readback_);
    if (FAILED(hr)) {
        status.add(hr_blocking("RND.DEVICE.QUERYBUF", "the timestamp readback buffer", hr));
        return status;
    }

    hr = create_committed(device_.get(), D3D12_HEAP_TYPE_UPLOAD,
                          buffer_desc(frame_constants_offset(kMaxFramesInFlight, 0), D3D12_RESOURCE_FLAG_NONE),
                          D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, constant_buffer_);
    if (FAILED(hr)) {
        status.add(hr_blocking("RND.DEVICE.CB", "the frame constant buffer", hr));
        return status;
    }
    D3D12_RANGE no_read{0, 0};
    hr = constant_buffer_.resource->Map(0, &no_read, reinterpret_cast<void**>(&constant_cpu_));
    if (FAILED(hr)) {
        status.add(hr_blocking("RND.DEVICE.CBMAP", "mapping the frame constant buffer", hr));
    }
    return status;
}

Status Preview::create_pipelines() {
    Status status;

    // Two root signatures, both explicit. The scene one is (b0 root CBV, t0 root SRV, a one-entry
    // SRV table for the batch's base colour, b1 root constants) — a per-frame constant block, a
    // per-instance structured buffer and per-batch material state, which is the shape `05` §3's
    // reconstructed RTS0 root signatures will be slotted alongside.
    D3D12_DESCRIPTOR_RANGE texture_range{};
    texture_range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    texture_range.NumDescriptors = 1;
    texture_range.BaseShaderRegister = 1;
    texture_range.OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;

    D3D12_ROOT_PARAMETER scene_params[23]{};
    scene_params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    scene_params[0].Descriptor.ShaderRegister = 0;
    scene_params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    scene_params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
    scene_params[1].Descriptor.ShaderRegister = 0;
    scene_params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
    // ★ ONE DESCRIPTOR PER TABLE, MOVED PER BATCH, rather than one unbounded array indexed by a
    //   root constant. A bounded table of one needs no resource-binding tier above 1 and no
    //   "every descriptor must be valid" rule, and the per-batch cost is the same single root
    //   binding the instance SRV already pays. It is measured in PreviewStats::texture_binds.
    scene_params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    scene_params[2].DescriptorTable.NumDescriptorRanges = 1;
    scene_params[2].DescriptorTable.pDescriptorRanges = &texture_range;
    scene_params[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    scene_params[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    scene_params[3].Constants.ShaderRegister = 1;
    // shade mode, mesh row, batch bits, pad, then codecs::MaterialLawParams (16 words)
    scene_params[3].Constants.Num32BitValues = kBatchConstants;
    scene_params[3].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    for (UINT p = 4; p < 7; ++p) {                  // t2..t4: the LIGHTUV resolve buffers
        scene_params[p].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
        scene_params[p].Descriptor.ShaderRegister = p - 2;
        scene_params[p].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
    }
    // t5 the GI array; t10, t11 DirOcc and PunOcc, then t17, t18 AO0 and AO1 in the next four heap slots
    D3D12_DESCRIPTOR_RANGE lightmap_ranges[3] = {texture_range, texture_range, texture_range};
    lightmap_ranges[0].BaseShaderRegister = 5;
    lightmap_ranges[1].BaseShaderRegister = 10;
    lightmap_ranges[1].NumDescriptors = 2;
    lightmap_ranges[2].BaseShaderRegister = 17;
    lightmap_ranges[2].NumDescriptors = 2;
    scene_params[7].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    scene_params[7].DescriptorTable.NumDescriptorRanges = 3;
    scene_params[7].DescriptorTable.pDescriptorRanges = lightmap_ranges;
    scene_params[7].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    D3D12_DESCRIPTOR_RANGE emissive_range = texture_range;
    emissive_range.BaseShaderRegister = 6;
    scene_params[8].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    scene_params[8].DescriptorTable.NumDescriptorRanges = 1;
    scene_params[8].DescriptorTable.pDescriptorRanges = &emissive_range;
    scene_params[8].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    scene_params[9].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;   // t7: each placement's volume
    scene_params[9].Descriptor.ShaderRegister = 7;
    scene_params[9].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
    // The level's k_irradiance textures as one fixed table indexed per pixel (a draw's instances
    // may sit in different volumes); unused entries hold null views.
    D3D12_DESCRIPTOR_RANGE volume_range = texture_range;
    volume_range.NumDescriptors = kSrvVolumeCount;
    volume_range.BaseShaderRegister = 0;
    volume_range.RegisterSpace = 1;
    scene_params[10].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    scene_params[10].DescriptorTable.NumDescriptorRanges = 1;
    scene_params[10].DescriptorTable.pDescriptorRanges = &volume_range;
    scene_params[10].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    scene_params[11].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;  // t0 space2: k_irradiance_transform rows
    scene_params[11].Descriptor.ShaderRegister = 0;
    scene_params[11].Descriptor.RegisterSpace = 2;
    scene_params[11].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    scene_params[12].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;   // t9: the runtime lights
    scene_params[12].Descriptor.ShaderRegister = 9;
    scene_params[12].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    D3D12_DESCRIPTOR_RANGE cascade_range{};   // t12: the cascades' moments
    cascade_range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    cascade_range.NumDescriptors = 1;
    cascade_range.BaseShaderRegister = 12;
    scene_params[13].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    scene_params[13].DescriptorTable.NumDescriptorRanges = 1;
    scene_params[13].DescriptorTable.pDescriptorRanges = &cascade_range;
    scene_params[13].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    D3D12_DESCRIPTOR_RANGE probe_range = cascade_range;   // t13: the reflection probes' cube array
    probe_range.BaseShaderRegister = 13;
    scene_params[14].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    scene_params[14].DescriptorTable.NumDescriptorRanges = 1;
    scene_params[14].DescriptorTable.pDescriptorRanges = &probe_range;
    scene_params[14].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    scene_params[15].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;   // t14: the probes' box records
    scene_params[15].Descriptor.ShaderRegister = 14;
    scene_params[15].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    scene_params[16].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;   // t15: each placement's probe
    scene_params[16].Descriptor.ShaderRegister = 15;
    scene_params[16].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
    D3D12_DESCRIPTOR_RANGE material_maps_range = texture_range;   // t0 space9: every material texture, by index
    material_maps_range.NumDescriptors = UINT_MAX;
    material_maps_range.BaseShaderRegister = 0;
    material_maps_range.RegisterSpace = 9;
    // t0 space10: the same descriptors again, read as Texture2DArray by the array-map programs.
    D3D12_DESCRIPTOR_RANGE material_array_maps_range = material_maps_range;
    material_array_maps_range.RegisterSpace = 10;
    material_array_maps_range.OffsetInDescriptorsFromTableStart = 0;
    const D3D12_DESCRIPTOR_RANGE material_ranges[] = {material_maps_range, material_array_maps_range};
    scene_params[18].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;   // t16: the material passes
    scene_params[18].Descriptor.ShaderRegister = 16;
    scene_params[18].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    scene_params[17].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    scene_params[17].DescriptorTable.NumDescriptorRanges = 2;
    scene_params[17].DescriptorTable.pDescriptorRanges = material_ranges;
    scene_params[17].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    scene_params[19].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;   // t8: layers 1-3 of layered batches
    scene_params[19].Descriptor.ShaderRegister = 8;
    scene_params[20].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;   // t19: the backdrop rows' lighting records
    scene_params[20].Descriptor.ShaderRegister = 19;
    scene_params[20].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
    scene_params[19].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    scene_params[21].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;   // t20: the SGDecal records, then the decal clusters
    scene_params[21].Descriptor.ShaderRegister = 20;
    scene_params[21].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    D3D12_DESCRIPTOR_RANGE scene_depth_range = cascade_range;   // t21: k_non_msaa_depth
    scene_depth_range.BaseShaderRegister = 21;
    scene_params[22].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    scene_params[22].DescriptorTable.NumDescriptorRanges = 1;
    scene_params[22].DescriptorTable.pDescriptorRanges = &scene_depth_range;
    scene_params[22].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

    // ★ THE SAMPLER IS AN ASSUMPTION AND IT IS NAMED AS ONE. The engine's own sampler descriptors
    //   are not among the decoded resources, so this is not a recovered value: trilinear, WRAP.
    //   WRAP because level art tiles and UVs outside [0,1] are ordinary in it -- CLAMP would smear
    //   the edge texel across every tiled surface, which is a visible, wrong answer rather than an
    //   undecided one. Anisotropy is deliberately NOT enabled: it is a quality knob nobody
    //   measured, and the game's setting for it is unknown.
    D3D12_STATIC_SAMPLER_DESC sampler{};
    sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    sampler.AddressU = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
    sampler.AddressV = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
    sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
    sampler.MaxLOD = D3D12_FLOAT32_MAX;
    sampler.ShaderRegister = 0;
    sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    // The lightmap sampler is the engine's own `k_linear_clamp_sampler`, named by the GI fetch.
    D3D12_STATIC_SAMPLER_DESC samplers[5] = {sampler, sampler, sampler, sampler, sampler};
    samplers[1].Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    samplers[1].AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    samplers[1].AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    samplers[1].AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    samplers[1].ShaderRegister = 1;
    // The layers' emissive maps past their edge (LayerEdge), otherwise sampled as the rest.
    samplers[2].AddressU = samplers[2].AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    samplers[2].ShaderRegister = 2;
    samplers[3].AddressU = samplers[3].AddressV = D3D12_TEXTURE_ADDRESS_MODE_BORDER;
    samplers[3].BorderColor = D3D12_STATIC_BORDER_COLOR_TRANSPARENT_BLACK;
    samplers[3].ShaderRegister = 3;
    samplers[4].AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    samplers[4].ShaderRegister = 4;

    D3D12_DESCRIPTOR_RANGE resolve_range{};
    resolve_range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    resolve_range.NumDescriptors = 1;
    resolve_range.BaseShaderRegister = 0;
    resolve_range.OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;
    D3D12_DESCRIPTOR_RANGE bloom_map_range = resolve_range;
    bloom_map_range.BaseShaderRegister = 1;
    D3D12_ROOT_PARAMETER resolve_params[4]{};
    resolve_params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    resolve_params[0].DescriptorTable.NumDescriptorRanges = 1;
    resolve_params[0].DescriptorTable.pDescriptorRanges = &resolve_range;
    resolve_params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    // b0, the same per-frame slot the scene pass reads: the tonemap resolve needs the level's look.
    resolve_params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    resolve_params[1].Descriptor.ShaderRegister = 0;
    resolve_params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    resolve_params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    resolve_params[2].DescriptorTable.NumDescriptorRanges = 1;
    resolve_params[2].DescriptorTable.pDescriptorRanges = &bloom_map_range;
    resolve_params[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    resolve_params[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    resolve_params[3].Constants.ShaderRegister = 1;
    resolve_params[3].Constants.Num32BitValues = 1;
    resolve_params[3].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    // bloom.hlsl: b0 its constants, t0 the pass's source.
    D3D12_ROOT_PARAMETER bloom_params[2]{};
    bloom_params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    bloom_params[0].Constants.Num32BitValues = sizeof(BloomConstants) / 4;
    bloom_params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    bloom_params[1] = resolve_params[0];

    const auto make_root = [&](const D3D12_ROOT_PARAMETER* params, UINT count,
                               D3D12_ROOT_SIGNATURE_FLAGS flags, Com<ID3D12RootSignature>& out,
                               const char* what, const D3D12_STATIC_SAMPLER_DESC* samplers = nullptr,
                               UINT sampler_count = 0) {
        D3D12_ROOT_SIGNATURE_DESC desc{};
        desc.NumParameters = count;
        desc.pParameters = params;
        desc.NumStaticSamplers = sampler_count;
        desc.pStaticSamplers = samplers;
        desc.Flags = flags;
        Com<ID3DBlob> blob;
        Com<ID3DBlob> error;
        HRESULT       hr = D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1,
                                                       blob.put(), error.put());
        if (SUCCEEDED(hr)) {
            hr = device_->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(),
                                              IID_PPV_ARGS(out.put()));
        }
        if (FAILED(hr)) status.add(hr_blocking("RND.PSO.ROOT", what, hr));
        return SUCCEEDED(hr);
    };

    if (!make_root(scene_params, static_cast<UINT>(std::size(scene_params)), D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT,
                   scene_root_, "the scene root signature", samplers, static_cast<UINT>(std::size(samplers)))) {
        return status;
    }
    // The engine's k_linear_clamp_sampler, the only sampler the bloom and tonemap passes name.
    D3D12_STATIC_SAMPLER_DESC linear_clamp = samplers[1];
    linear_clamp.ShaderRegister = 0;
    if (!make_root(resolve_params, 4, D3D12_ROOT_SIGNATURE_FLAG_NONE, resolve_root_,
                   "the resolve root signature", &linear_clamp, 1)
        || !make_root(bloom_params, 2, D3D12_ROOT_SIGNATURE_FLAG_NONE, bloom_root_,
                      "the bloom root signature", &linear_clamp, 1)) {
        return status;
    }
    // The cascade conversion and blur: b0 constants, t0 the caster depth, t1 the blur source, u0 the output.
    D3D12_DESCRIPTOR_RANGE cascade_ranges[3]{};
    for (UINT r = 0; r < 3; ++r) {
        cascade_ranges[r].RangeType = r < 2 ? D3D12_DESCRIPTOR_RANGE_TYPE_SRV : D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
        cascade_ranges[r].NumDescriptors = 1;
        cascade_ranges[r].BaseShaderRegister = r < 2 ? r : 0;
    }
    D3D12_ROOT_PARAMETER cascade_params[4]{};
    cascade_params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    cascade_params[0].Constants.Num32BitValues = 4;
    for (UINT p = 1; p < 4; ++p) {
        cascade_params[p].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        cascade_params[p].DescriptorTable.NumDescriptorRanges = 1;
        cascade_params[p].DescriptorTable.pDescriptorRanges = &cascade_ranges[p - 1];
    }
    if (!make_root(cascade_params, 4, D3D12_ROOT_SIGNATURE_FLAG_NONE, cascade_root_, "the cascade root signature")) {
        return status;
    }

    static const D3D12_INPUT_ELEMENT_DESC mesh_layout[] = {   // static: forward_desc_ keeps a pointer
        {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
        {"NORMAL", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 12, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
        {"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 24, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
        {"COLOR", 0, DXGI_FORMAT_R8G8B8A8_UNORM, 0, 32, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
        {"TANGENT", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 36, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
        {"COLOR", 1, DXGI_FORMAT_R8G8B8A8_UNORM, 0, 52, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
        {"TEXCOORD", 1, DXGI_FORMAT_R32G32_FLOAT, 0, 56, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
    };
    const D3D12_INPUT_ELEMENT_DESC line_layout[] = {
        {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
        {"COLOR", 0, DXGI_FORMAT_R8G8B8A8_UNORM, 0, 12, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
    };

    D3D12_GRAPHICS_PIPELINE_STATE_DESC base{};
    base.pRootSignature = scene_root_.get();
    base.VS = {kSceneVs, sizeof kSceneVs};
    base.SampleMask = UINT_MAX;
    base.RasterizerState = raster_state(D3D12_CULL_MODE_BACK);
    base.BlendState = blend_state(false);
    base.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    base.InputLayout = {mesh_layout, static_cast<UINT>(std::size(mesh_layout))};
    base.DSVFormat = kDepthFormat;
    base.SampleDesc.Count = 1;

    // Stage 2 — depth prepass. The SAME vertex shader as the forward pass, deliberately: two
    // shaders that compute the same clip position are only bit-identical by luck, and the forward
    // pass's depth test relies on the values agreeing.
    D3D12_GRAPHICS_PIPELINE_STATE_DESC depth_desc = base;
    depth_desc.DepthStencilState = depth_state(true, kDepthWriteFunc);
    depth_desc.NumRenderTargets = 0;
    HRESULT hr = dx::create_pipeline(device_, "depth", &depth_desc, IID_PPV_ARGS(pso_depth_.put()));
    if (FAILED(hr)) {
        status.add(hr_blocking("RND.PSO.DEPTH", "the depth-prepass pipeline state", hr));
        return status;
    }

    D3D12_GRAPHICS_PIPELINE_STATE_DESC forward_desc = base;
    forward_desc.PS = {kSceneGenericPs, sizeof kSceneGenericPs};
    forward_desc.DepthStencilState = depth_state(false, kDepthTestFunc);
    forward_desc.NumRenderTargets = 1;
    forward_desc.RTVFormats[0] = kHdrFormat;
    forward_desc_ = forward_desc;

    // An alpha-tested batch clips in the prepass too, or the forward pass's depth test would let it
    // draw over whatever the clipped texels left behind.
    D3D12_GRAPHICS_PIPELINE_STATE_DESC clip_desc = depth_desc;

    // The cascades' casters. The engine's caster rasterizer state is not determined (csm_spec.md B): each
    // batch culls as its prepass does, no hardware bias (the lookup biases by 0.0004), and depth clip off so
    // a caster between the sun and the fitted sphere's near plane still casts. Standard [0, 1] depth.
    D3D12_GRAPHICS_PIPELINE_STATE_DESC caster_desc = depth_desc;
    caster_desc.RasterizerState.DepthClipEnable = FALSE;
    caster_desc.DepthStencilState = depth_state(true, D3D12_COMPARISON_FUNC_LESS_EQUAL);
    caster_desc.SampleDesc.Count = kCascadeMsaa;
    hr = dx::create_pipeline(device_, "cascade-depth", &caster_desc, IID_PPV_ARGS(pso_cascade_depth_.put()));

    // The forward shader's three pipeline states; blend_pso makes the rest.
    pipelines_ = std::make_unique<dx::PipelineCompiler>(device_.get(), pipeline_workers());
    const ForwardPsoRequest requests[] = {{&pso_forward_, forward_desc, false},
                                          {&pso_depth_clip_, clip_desc, false},
                                          {&pso_cascade_clip_, caster_desc, false}};
    make_forward_psos(requests);
    D3D12_GRAPHICS_PIPELINE_STATE_DESC alpha_desc = clip_desc;
    alpha_desc.PS = {kSceneDepthClipPs, sizeof kSceneDepthClipPs};
    HRESULT alpha_hr = dx::create_pipeline(device_, "depth-alpha", &alpha_desc, IID_PPV_ARGS(pso_depth_alpha_.put()));
    alpha_desc = caster_desc;
    alpha_desc.PS = {kSceneDepthClipPs, sizeof kSceneDepthClipPs};
    if (SUCCEEDED(alpha_hr)) alpha_hr = dx::create_pipeline(device_, "cascade-alpha", &alpha_desc, IID_PPV_ARGS(pso_cascade_alpha_.put()));
    if (FAILED(alpha_hr)) {
        status.add(hr_blocking("RND.PSO.DEPTHCLIP", "CreateGraphicsPipelineState (alpha-tested depth)", alpha_hr));
        return status;
    }
    if (!pso_forward_.generic) {
        status.add(blocking("RND.PSO.FORWARD", "the device refused the forward-opaque pipeline state."));
        return status;
    }
    if (!pso_depth_clip_.generic) {
        status.add(blocking("RND.PSO.DEPTHCLIP", "the device refused the alpha-tested depth-prepass pipeline state."));
        return status;
    }
    if (SUCCEEDED(hr) && !pso_cascade_clip_.generic) hr = E_FAIL;
    if (SUCCEEDED(hr)) {
        D3D12_COMPUTE_PIPELINE_STATE_DESC compute{};
        compute.pRootSignature = cascade_root_.get();
        compute.CS = {kCascadeMomentsCs, sizeof kCascadeMomentsCs};
        hr = dx::create_pipeline(device_, "cascade-moments", &compute, IID_PPV_ARGS(pso_cascade_moments_.put()));
        if (SUCCEEDED(hr)) {
            compute.CS = {kCascadeBlurCs, sizeof kCascadeBlurCs};
            hr = dx::create_pipeline(device_, "cascade-blur", &compute, IID_PPV_ARGS(pso_cascade_blur_.put()));
        }
    }
    if (FAILED(hr)) {
        status.add(hr_blocking("RND.PSO.CASCADE", "the sun cascades' pipeline states", hr));
        return status;
    }

    D3D12_GRAPHICS_PIPELINE_STATE_DESC overlay_desc = forward_desc;
    overlay_desc.VS = {kOverlayVs, sizeof kOverlayVs};
    overlay_desc.PS = {kOverlayPs, sizeof kOverlayPs};
    overlay_desc.InputLayout = {line_layout, 2};
    overlay_desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE;
    overlay_desc.RasterizerState = raster_state(D3D12_CULL_MODE_NONE);
    overlay_desc.BlendState = blend_state(true);
    hr = dx::create_pipeline(device_, "overlay", &overlay_desc, IID_PPV_ARGS(pso_overlay_.put()));
    if (FAILED(hr)) {
        status.add(hr_blocking("RND.PSO.OVERLAY", "the overlay pipeline state", hr));
        return status;
    }
    // Face mode's highlight lies on the surface it marks; the bias wins the depth tie that the
    // CPU-transformed copy of a triangle would otherwise lose to the GPU's own transform. It draws
    // on the display target after the resolve, so bloom and exposure never see it.
    D3D12_GRAPHICS_PIPELINE_STATE_DESC face_line_desc = overlay_desc;
    face_line_desc.RTVFormats[0] = kDisplaySrgbFormat;
    face_line_desc.RasterizerState.DepthBias = kReverseZ ? kFaceDepthBias : -kFaceDepthBias;
    face_line_desc.RasterizerState.SlopeScaledDepthBias = kReverseZ ? kFaceSlopeBias : -kFaceSlopeBias;
    hr = dx::create_pipeline(device_, "face-line", &face_line_desc, IID_PPV_ARGS(pso_face_line_.put()));
    D3D12_GRAPHICS_PIPELINE_STATE_DESC face_fill_desc = face_line_desc;
    face_fill_desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    if (SUCCEEDED(hr)) hr = dx::create_pipeline(device_, "face-fill", &face_fill_desc, IID_PPV_ARGS(pso_face_fill_.put()));
    if (FAILED(hr)) {
        status.add(hr_blocking("RND.PSO.FACE", "the face-mode overlay pipeline state", hr));
        return status;
    }
    const Status wire_pass = gizmo_wires_.create(device_.get(), kDisplayFormat, kDepthFormat, kReverseZ);
    for (const Diagnostic& d : wire_pass.diagnostics()) status.add(d);
    if (!wire_pass.ok()) return status;
    const Status light_pass = volume_lights_.create(device_.get(), kHdrFormat, kDepthFormat, kReverseZ);
    for (const Diagnostic& d : light_pass.diagnostics()) status.add(d);
    if (!light_pass.ok()) return status;
    const Status collision_pass = collision_.create(device_.get(), kDisplayFormat, kDepthFormat, kReverseZ);
    for (const Diagnostic& d : collision_pass.diagnostics()) status.add(d);
    if (!collision_pass.ok()) return status;

    D3D12_GRAPHICS_PIPELINE_STATE_DESC outline_desc = forward_desc;
    outline_desc.RasterizerState = raster_state(D3D12_CULL_MODE_NONE);
    outline_desc.RasterizerState.FillMode = D3D12_FILL_MODE_WIREFRAME;
    if (validation_flat_shading()) outline_desc.PS = validation_colour_ps(false);
    hr = dx::create_pipeline(device_, "outline", &outline_desc, IID_PPV_ARGS(pso_outline_.put()));
    outline_desc.RasterizerState.CullMode = D3D12_CULL_MODE_FRONT;
    if (SUCCEEDED(hr)) hr = dx::create_pipeline(device_, "silhouette", &outline_desc, IID_PPV_ARGS(pso_silhouette_.put()));
    if (FAILED(hr)) {
        status.add(hr_blocking("RND.PSO.OUTLINE", "the selection-outline pipeline state", hr));
        return status;
    }
    // View > Debug > Overdraw: every layer adds, hidden ones too, so no depth test.
    D3D12_GRAPHICS_PIPELINE_STATE_DESC overdraw_desc = forward_desc;
    overdraw_desc.BlendState.RenderTarget[0].BlendEnable = TRUE;
    overdraw_desc.BlendState.RenderTarget[0].SrcBlend = D3D12_BLEND_ONE;
    overdraw_desc.BlendState.RenderTarget[0].DestBlend = D3D12_BLEND_ONE;
    overdraw_desc.BlendState.RenderTarget[0].SrcBlendAlpha = D3D12_BLEND_ONE;
    overdraw_desc.BlendState.RenderTarget[0].DestBlendAlpha = D3D12_BLEND_ONE;
    overdraw_desc.DepthStencilState.DepthEnable = FALSE;
    if (FAILED(dx::create_pipeline(device_, "debug-overdraw", &overdraw_desc, IID_PPV_ARGS(pso_debug_overdraw_.put())))) {
        std::fprintf(stderr, "pso-compile: the Overdraw debug view's pipeline state was refused; Overdraw draws shaded\n");
    }

    D3D12_GRAPHICS_PIPELINE_STATE_DESC resolve_desc{};
    resolve_desc.pRootSignature = resolve_root_.get();
    resolve_desc.VS = {kResolveVs, sizeof kResolveVs};
    resolve_desc.PS = {kResolvePs, sizeof kResolvePs};
    resolve_desc.SampleMask = UINT_MAX;
    resolve_desc.RasterizerState = raster_state(D3D12_CULL_MODE_NONE);
    resolve_desc.BlendState = blend_state(false);
    resolve_desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    resolve_desc.NumRenderTargets = 1;
    resolve_desc.RTVFormats[0] = kDisplaySrgbFormat;
    resolve_desc.SampleDesc.Count = 1;
    hr = dx::create_pipeline(device_, "resolve", &resolve_desc, IID_PPV_ARGS(pso_resolve_.put()));
    if (FAILED(hr)) {
        status.add(hr_blocking("RND.PSO.RESOLVE", "the display-resolve pipeline state", hr));
        return status;
    }

    D3D12_GRAPHICS_PIPELINE_STATE_DESC bloom_desc = resolve_desc;
    bloom_desc.pRootSignature = bloom_root_.get();
    bloom_desc.RTVFormats[0] = kBloomFormat;
    for (const auto& [ps, size, out] : {std::tuple{kBloomThresholdPs, sizeof kBloomThresholdPs, &pso_bloom_threshold_},
                                        std::tuple{kBloomResamplePs, sizeof kBloomResamplePs, &pso_bloom_resample_},
                                        std::tuple{kBloomBlurPs, sizeof kBloomBlurPs, &pso_bloom_blur_},
                                        std::tuple{kBloomKawasePs, sizeof kBloomKawasePs, &pso_bloom_kawase_}}) {
        bloom_desc.PS = {ps, size};
        hr = dx::create_pipeline(device_, "bloom", &bloom_desc, IID_PPV_ARGS(out->put()));
        if (FAILED(hr)) {
            status.add(hr_blocking("RND.PSO.BLOOM", "a bloom pipeline state", hr));
            return status;
        }
    }
    return status;
}

Status Preview::create_static_geometry() {
    Status                  status;
    std::vector<MeshVertex> vertices;
    std::vector<u16>        indices;
    build_cube(vertices, indices);
    cube_vertex_count_ = static_cast<UINT>(vertices.size());
    cube_index_count_ = static_cast<UINT>(indices.size());

    const UINT64 vertex_bytes = vertices.size() * sizeof(MeshVertex);
    const UINT64 index_bytes = indices.size() * sizeof(u16);
    // ★ NOT A FALLBACK TEXTURE. This one texel exists so the descriptor table is never left
    //   pointing at a stale view for a batch that does not sample: the shader's `shade_mode` has
    //   already decided not to read it. A batch whose base colour FAILED to load does not get this
    //   -- it gets the missing-texture flag, because substituting a colour for a texture that
    //   should be there is exactly the silent wrong answer this preview exists to prevent.
    const u32    default_texel = 0xFF000000u;
    const UINT64 default_offset = (vertex_bytes + index_bytes + 511u) & ~UINT64{511};

    Tracked staging;
    if (FAILED(create_committed(device_.get(), D3D12_HEAP_TYPE_UPLOAD,
                                buffer_desc(default_offset + 256, D3D12_RESOURCE_FLAG_NONE),
                                D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, staging))
        || FAILED(create_committed(device_.get(), D3D12_HEAP_TYPE_DEFAULT,
                                   texture2d_desc(DXGI_FORMAT_R8G8B8A8_UNORM, 1, 1,
                                                  D3D12_RESOURCE_FLAG_NONE),
                                   D3D12_RESOURCE_STATE_COPY_DEST, nullptr, default_texture_))
        || FAILED(create_committed(device_.get(), D3D12_HEAP_TYPE_DEFAULT,
                                   buffer_desc(vertex_bytes, D3D12_RESOURCE_FLAG_NONE),
                                   D3D12_RESOURCE_STATE_COPY_DEST, nullptr, cube_vertices_))
        || FAILED(create_committed(device_.get(), D3D12_HEAP_TYPE_DEFAULT,
                                   buffer_desc(index_bytes, D3D12_RESOURCE_FLAG_NONE),
                                   D3D12_RESOURCE_STATE_COPY_DEST, nullptr, cube_indices_))) {
        status.add(blocking("RND.GEOM.ALLOC", "the marker cube's buffers could not be allocated."));
        return status;
    }

    u8*         mapped = nullptr;
    D3D12_RANGE no_read{0, 0};
    if (FAILED(staging.resource->Map(0, &no_read, reinterpret_cast<void**>(&mapped)))) {
        status.add(blocking("RND.GEOM.MAP", "the marker cube's upload buffer could not be mapped."));
        return status;
    }
    std::memcpy(mapped, vertices.data(), static_cast<std::size_t>(vertex_bytes));
    std::memcpy(mapped + vertex_bytes, indices.data(), static_cast<std::size_t>(index_bytes));
    std::memcpy(mapped + default_offset, &default_texel, sizeof default_texel);
    staging.resource->Unmap(0, nullptr);

    FrameSlot& slot = frames_[frame_index_];
    slot.allocator->Reset();
    list_->Reset(slot.allocator.get(), nullptr);
    list_->CopyBufferRegion(cube_vertices_.get(), 0, staging.get(), 0, vertex_bytes);
    list_->CopyBufferRegion(cube_indices_.get(), 0, staging.get(), vertex_bytes, index_bytes);

    D3D12_TEXTURE_COPY_LOCATION texel_dst{};
    texel_dst.pResource = default_texture_.get();
    texel_dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    texel_dst.SubresourceIndex = 0;
    D3D12_TEXTURE_COPY_LOCATION texel_src{};
    texel_src.pResource = staging.get();
    texel_src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    texel_src.PlacedFootprint.Offset = default_offset;
    texel_src.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    texel_src.PlacedFootprint.Footprint.Width = 1;
    texel_src.PlacedFootprint.Footprint.Height = 1;
    texel_src.PlacedFootprint.Footprint.Depth = 1;
    texel_src.PlacedFootprint.Footprint.RowPitch = D3D12_TEXTURE_DATA_PITCH_ALIGNMENT;
    list_->CopyTextureRegion(&texel_dst, 0, 0, 0, &texel_src, nullptr);

    cube_vertices_.barrier(list_.get(), D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
    cube_indices_.barrier(list_.get(), D3D12_RESOURCE_STATE_INDEX_BUFFER);
    default_texture_.barrier(list_.get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    list_->Close();
    ID3D12CommandList* lists[] = {list_.get()};
    d3d12_trace_submit(queue_.get(), "direct list", fence_next_);
    queue_->ExecuteCommandLists(1, lists);
    status = wait_for_gpu();
    if (!status.ok()) {
        // The copies out of `staging` may still run: it stays alive until every submission has completed.
        echo::gpusafe::GpuParking::instance().park("the marker cube's upload buffer", release_progress(), 1,
                                                   std::make_shared<Tracked>(std::move(staging)));
        return status;
    }

    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Texture2D.MipLevels = 1;
    device_->CreateShaderResourceView(default_texture_.get(), &srv, srv_cpu_at(kSrvDefaultTexture));
    return status;
}

// ★★ THE TEXTURE UPLOAD, AND THE ONE PLACE THE COLOUR SPACE COULD HAVE BEEN LOST.
//
//    `desc.Format` and the SRV's `Format` are both `TextureUpload::dxgi_format` VERBATIM. The
//    engine hands the DDS to DirectXTex with flags = 0 -- no forceSRGB, no remap -- and the
//    resource states the same thing a second time at +220, agreeing with the format on
//    12,275/12,275 assets. Forcing sRGB onto a linear map destroys it and stripping it from a base
//    colour washes it out, and NEITHER shows up as an error.
//
//    Staging is flushed in bounded chunks rather than in one heap the size of the whole level, and
//    the CPU-side texels are released as they land, so peak host memory is the library plus one
//    chunk instead of twice the library.
Status Preview::upload_textures() {
    Status status;
    textures_.clear();
    pending_textures_.clear();
    texture_bytes_ = 0;
    if (materials_.textures.empty()) return status;

    status = create_srv_heap(static_cast<UINT>(materials_.textures.size()));
    if (!status.ok()) return status;

    textures_.resize(materials_.textures.size());
    std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> footprints;
    std::vector<UINT>                               row_counts;
    std::vector<UINT64>                             row_bytes;

    FrameSlot& slot = frames_[frame_index_];
    slot.allocator->Reset();
    list_->Reset(slot.allocator.get(), nullptr);
    UINT64 staged = 0;
    bool   open = true;

    const auto flush = [&]() -> Status {
        Status flushed;
        list_->Close();
        ID3D12CommandList* lists[] = {list_.get()};
        d3d12_trace_submit(queue_.get(), "direct list", fence_next_);
        queue_->ExecuteCommandLists(1, lists);
        flushed = wait_for_gpu();
        staged = 0;
        open = false;
        return flushed;
    };
    const auto reopen = [&]() {
        if (open) return;
        frames_[frame_index_].allocator->Reset();
        list_->Reset(frames_[frame_index_].allocator.get(), nullptr);
        open = true;
    };

    const auto abandon = [&](std::size_t index) { abandon_texture(index); };

    for (std::size_t i = 0; i < materials_.textures.size(); ++i) {
        TextureUpload& upload = materials_.textures[i];
        if (!material_texture_shape_ok(upload)) {
            status.add(blocking("RND.TEX.MIPS", "a texture declares a mip or slice count this uploader "
                                                "cannot address."));
            abandon(i);
            continue;
        }
        const D3D12_RESOURCE_DESC desc = material_texture_desc(upload);
        const UINT mips = static_cast<UINT>(upload.levels.size());   // every subresource: mips x slices
        footprints.resize(mips);
        row_counts.resize(mips);
        row_bytes.resize(mips);
        if (FAILED(create_committed(device_.get(), D3D12_HEAP_TYPE_DEFAULT, desc,
                                    D3D12_RESOURCE_STATE_COPY_DEST, nullptr, textures_[i]))) {
            status.add(blocking("RND.TEX.ALLOC", "a base-colour texture could not be allocated on "
                                                 "the GPU. The submeshes that name it draw the "
                                                 "missing-texture flag."));
            abandon(i);
            continue;
        }
        TexturePlacement placed = place_texture(device_.get(), desc, mips, staged, footprints.data(), row_counts.data(),
                                                row_bytes.data());
        if (staged > 0 && placed.end > texture_staging_bytes_) {
            const Status flushed = flush();
            for (const Diagnostic& d : flushed.diagnostics()) status.add(d);
            if (!flushed.ok()) return status;
            placed = place_texture(device_.get(), desc, mips, 0, footprints.data(), row_counts.data(), row_bytes.data());
        }
        reopen();
        if (texture_staging_bytes_ < std::max(placed.end, kTextureUploadChunk)) {
            const UINT64 bytes = std::max(placed.end, kTextureUploadChunk);
            if (texture_staging_cpu_ != nullptr && texture_staging_) {
                texture_staging_.resource->Unmap(0, nullptr);
                texture_staging_cpu_ = nullptr;
            }
            if (FAILED(create_committed(device_.get(), D3D12_HEAP_TYPE_UPLOAD,
                                        buffer_desc(bytes, D3D12_RESOURCE_FLAG_NONE),
                                        D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                        texture_staging_))) {
                status.add(blocking("RND.TEX.STAGE",
                                    "the texture upload buffer could not be allocated."));
                return status;
            }
            D3D12_RANGE no_read{0, 0};
            if (FAILED(texture_staging_.resource->Map(0, &no_read,
                                                      reinterpret_cast<void**>(&texture_staging_cpu_)))) {
                status.add(blocking("RND.TEX.STAGEMAP",
                                    "the texture upload buffer could not be mapped."));
                return status;
            }
            texture_staging_bytes_ = bytes;
            staged = 0;
        }

        copy_texture_levels(list_.get(), textures_[i].get(), upload, footprints.data(), row_counts.data(),
                            row_bytes.data(), mips, texture_staging_cpu_, texture_staging_.get());
        textures_[i].barrier(list_.get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        staged = placed.end;
        texture_bytes_ += placed.end - placed.base;

        write_texture_srv(static_cast<UINT>(i));   // ★ the format UNCHANGED: the resource's own
        // The bytes are on their way to the GPU and the library's copy is dead weight from here.
        upload.texels.clear();
        upload.texels.shrink_to_fit();
    }

    if (open) {
        const Status flushed = flush();
        for (const Diagnostic& d : flushed.diagnostics()) status.add(d);
    }
    return status;
}

Status Preview::wait_for_gpu() {
    ++stats_.gpu_idle_waits;
    Status status;
    if (!queue_ || !fence_) return status;
    const u64 target = fence_next_++;
    if (FAILED(queue_->Signal(fence_.get(), target))) {
        status.add(blocking("RND.SYNC.SIGNAL", "the GPU fence could not be signalled."));
        return status;
    }
    // ★ BOUNDED (05 §8). An unbounded wait on a hung GPU is an editor that never comes back; a bounded one is a
    //   diagnostic. The fence is re-read after every wake: an event armed by an earlier wait that gave up can
    //   fire for an older value, and trusting it would free what the GPU is still running.
    if (echo::gpusafe::wait_fence(fence_.get(), target, fence_event_, 2000) != echo::gpusafe::FenceWait::Done) {
        status.add(blocking("RND.SYNC.TIMEOUT",
                            "the GPU made no progress for 2 s, or the device was lost. The preview is stopping "
                            "rather than hanging the editor."));
        device_lost_ = true;
        return status;   // the slots' frames may still be running: their allocators stay untouched
    }
    for (UINT i = 0; i < frames_in_flight_; ++i) frames_[i].fence_value = 0;
    return status;
}

Status Preview::check_device_removed(const char* where) {
    Status status;
    if (!device_) return status;
    const HRESULT reason = device_->GetDeviceRemovedReason();
    if (reason == S_OK) return status;
    device_lost_ = true;
    echo::gpusafe::note_device_lost(reason, where);
    ++stats_.device_resets;
    status.add(hr_blocking("RND.DEVICE.REMOVED", std::string("the graphics device was removed at ") + where,
                           reason));
    return status;
}

void Preview::drain_validation() {
    if (!info_queue_) return;
    if (d3d12_validate()) {
        stats_.validation_errors += report_validation_messages(device_.get());
        return;
    }
    const UINT64 stored = info_queue_->GetNumStoredMessages();
    for (UINT64 i = 0; i < stored; ++i) {
        SIZE_T bytes = 0;
        if (FAILED(info_queue_->GetMessage(i, nullptr, &bytes)) || bytes == 0) continue;
        std::vector<u8> raw(bytes);
        D3D12_MESSAGE*  message = reinterpret_cast<D3D12_MESSAGE*>(raw.data());
        if (FAILED(info_queue_->GetMessage(i, message, &bytes))) continue;
        ++stats_.validation_messages;
        if (message->Severity == D3D12_MESSAGE_SEVERITY_CORRUPTION
            || message->Severity == D3D12_MESSAGE_SEVERITY_ERROR) {
            ++stats_.validation_errors;
        }
    }
    info_queue_->ClearStoredMessages();
}

void Preview::stamp(ID3D12GraphicsCommandList* list, UINT slot) {
    list->EndQuery(query_heap_.get(), D3D12_QUERY_TYPE_TIMESTAMP,
                   frame_index_ * kTimestampsPerFrame + slot);
}

Status Preview::set_scene(SceneData data) {
    ++stats_.scene_rebuilds;
    live_.reset(std::move(data), MeshScene{});
    batch_geometry_.clear();
    sync_live_counters();
    return Status{};
}

Status Preview::set_mesh_scene(MeshScene mesh) {
    Status status = wait_for_gpu();   // the level's geometry buffers are replaced whole
    if (!status.ok()) return status;
    release_retired(true);
    ++stats_.mesh_rebuilds;
    lightmaps_ = LightmapScene{};   // bound to the old geometry; the caller hands over the new one
    drop_staged(staged_gi_);
    drop_staged(staged_probes_);
    overlay_stale_ = true;
    for (const Diagnostic& d : mesh.diagnostics) status.add(d);

    SceneData scene = live_.scene();
    mesh_vertices_.resource.reset();
    batch_centres_.clear();
    mesh_indices_.resource.reset();
    mesh_env_light_.resource.reset();
    mesh_index_count_ = static_cast<UINT>(mesh.indices.size());
    mesh_vertex_capacity_ = 0;
    mesh_index_capacity_ = 0;
    mesh_vertices_on_gpu_ = 0;
    mesh_indices_on_gpu_ = 0;
    pending_textures_.clear();
    batch_geometry_.clear();
    if (mesh.vertices.empty() || mesh.indices.empty() || mesh.instances.empty()) {
        live_.reset(std::move(scene), std::move(mesh));
        return status;
    }

    const UINT64 vertex_bytes = mesh.vertices.size() * sizeof(MeshVertexPNT);
    const UINT64 index_bytes = mesh.indices.size() * sizeof(u32);
    const UINT64 env_bytes = mesh.env_lighting.size() * sizeof(u32);
    const UINT64 total = vertex_bytes + index_bytes + env_bytes;

    if (FAILED(create_committed(device_.get(), D3D12_HEAP_TYPE_UPLOAD,
                                buffer_desc(total, D3D12_RESOURCE_FLAG_NONE),
                                D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, mesh_staging_))
        || FAILED(create_committed(device_.get(), D3D12_HEAP_TYPE_DEFAULT,
                                   buffer_desc(vertex_bytes, D3D12_RESOURCE_FLAG_NONE),
                                   D3D12_RESOURCE_STATE_COPY_DEST, nullptr, mesh_vertices_))
        || FAILED(create_committed(device_.get(), D3D12_HEAP_TYPE_DEFAULT,
                                   buffer_desc(index_bytes, D3D12_RESOURCE_FLAG_NONE),
                                   D3D12_RESOURCE_STATE_COPY_DEST, nullptr, mesh_indices_))
        || (env_bytes > 0
            && FAILED(create_committed(device_.get(), D3D12_HEAP_TYPE_DEFAULT, buffer_desc(env_bytes, D3D12_RESOURCE_FLAG_NONE),
                                       D3D12_RESOURCE_STATE_COPY_DEST, nullptr, mesh_env_light_)))) {
        status.add(blocking("RND.MESH.ALLOC",
                            "the level geometry buffers could not be allocated ("
                                + std::to_string(total / (1024 * 1024)) + " MB)."));
        return status;
    }

    u8*         mapped = nullptr;
    D3D12_RANGE no_read{0, 0};
    if (FAILED(mesh_staging_.resource->Map(0, &no_read, reinterpret_cast<void**>(&mapped)))) {
        status.add(blocking("RND.MESH.MAP", "the level geometry upload buffer could not be mapped."));
        return status;
    }
    std::memcpy(mapped, mesh.vertices.data(), static_cast<std::size_t>(vertex_bytes));
    std::memcpy(mapped + vertex_bytes, mesh.indices.data(), static_cast<std::size_t>(index_bytes));
    if (env_bytes > 0) std::memcpy(mapped + vertex_bytes + index_bytes, mesh.env_lighting.data(), static_cast<std::size_t>(env_bytes));
    mesh_staging_.resource->Unmap(0, nullptr);

    FrameSlot& slot = frames_[frame_index_];
    slot.allocator->Reset();
    list_->Reset(slot.allocator.get(), nullptr);
    list_->CopyBufferRegion(mesh_vertices_.get(), 0, mesh_staging_.get(), 0, vertex_bytes);
    list_->CopyBufferRegion(mesh_indices_.get(), 0, mesh_staging_.get(), vertex_bytes, index_bytes);
    mesh_vertices_.barrier(list_.get(), D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
    mesh_indices_.barrier(list_.get(), D3D12_RESOURCE_STATE_INDEX_BUFFER);
    if (env_bytes > 0) {
        list_->CopyBufferRegion(mesh_env_light_.get(), 0, mesh_staging_.get(), vertex_bytes + index_bytes, env_bytes);
        mesh_env_light_.barrier(list_.get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    }
    list_->Close();
    ID3D12CommandList* lists[] = {list_.get()};
    d3d12_trace_submit(queue_.get(), "direct list", fence_next_);
    queue_->ExecuteCommandLists(1, lists);
    Status drained = wait_for_gpu();
    for (const Diagnostic& d : drained.diagnostics()) status.add(d);
    if (!drained.ok()) return status;   // the copy may still read the staging buffer
    mesh_staging_.resource.reset();
    mesh_vertex_capacity_ = vertex_bytes;
    mesh_index_capacity_ = index_bytes;
    mesh_vertices_on_gpu_ = mesh.vertices.size();
    mesh_indices_on_gpu_ = mesh.indices.size();

    live_.reset(std::move(scene), std::move(mesh));
    materials_ = MaterialScene{};
    ++batch_layers_version_;
    textures_.clear();
    texture_bytes_ = 0;
    streamer_.reset();
    texture_mips_.clear();
    texture_inflight_.clear();
    texture_texel_bytes_ = 0;
    return status;
}

Status Preview::set_material_scene(MaterialScene materials) {
    Status status = wait_for_gpu();
    if (!status.ok()) return status;
    release_retired(true);   // the last step of a scene load, and a closed map draws no frame that would free the old lighting
    for (const Diagnostic& d : materials.diagnostics) status.add(d);

    // ★ THE BATCH TABLES ARE INDEXED, NEVER SEARCHED, so they have to be the right length for THIS
    //   geometry. A shorter table would silently leave the tail of the level flat, which looks
    //   exactly like a level whose last materials bind nothing.
    if (!materials.batch_mode.empty() && materials.batch_mode.size() != live_.mesh().batches.size()) {
        status.add(blocking("RND.MAT.BATCHES",
                            "the material scene describes " + std::to_string(materials.batch_mode.size())
                                + " batches and the geometry has " + std::to_string(live_.mesh().batches.size())
                                + ". These must be the same build."));
        return status;
    }

    ++stats_.material_rebuilds;
    materials_ = std::move(materials);
    materials_.batch_layers.resize(materials_.batch_law.size());
    for (std::size_t b = 0; b < materials_.batch_law.size(); ++b) materials_.batch_law[b].layer_row = static_cast<u32>(b);
    ++batch_layers_version_;
    streamer_.reset();
    texture_mips_.clear();
    texture_inflight_.clear();
    Status uploaded = upload_textures();
    for (const Diagnostic& d : uploaded.diagnostics()) status.add(d);
    start_texture_streaming();
    bind_decal_textures();
    prepare_blend_psos();
    drain_validation();
    stats_.textures_resident = static_cast<u32>(textures_.size());
    stats_.texture_bytes = texture_bytes_;
    return status;
}

Status Preview::set_look(const LookConstants& constants) {
    Status status;
    look_ = resolve_look(constants);
    if (!look_.apply) {
        // ★ AN INFO, NOT A FAILURE. The call succeeded and the renderer is in a defined state: it
        //   will show the untonemapped image. `13` §5.4 closes the permitted-warning set, and this
        //   is not a correctness result, so Info is the right severity and the shell surfaces it.
        status.add({Severity::Info, "RND.LOOK.NOT_APPLIED", look_.why, "tonemap", {}});
    }
    return status;
}

void Preview::write_lightmap_srv() {
    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.Format = lightmap_gi_ ? lightmap_gi_.get()->GetDesc().Format : DXGI_FORMAT_BC6H_UF16;
    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Texture2DArray.MipLevels = 1;
    srv.Texture2DArray.ArraySize = lightmap_gi_ ? lightmap_gi_.get()->GetDesc().DepthOrArraySize : 1;
    device_->CreateShaderResourceView(lightmap_gi_.get(), &srv, srv_cpu_at(kSrvLightmapGi));
    const std::pair<const Tracked*, UINT> occlusion[] = {{&lightmap_dir_occ_, kSrvDirOcc}, {&lightmap_pun_occ_, kSrvPunOcc},
                                                         {&lightmap_ao0_, kSrvAo0}, {&lightmap_ao1_, kSrvAo1}};
    for (const auto& [map, slot] : occlusion) {
        srv.Format = *map ? map->get()->GetDesc().Format : DXGI_FORMAT_BC4_UNORM;
        srv.Texture2DArray.ArraySize = *map ? map->get()->GetDesc().DepthOrArraySize : 1;
        device_->CreateShaderResourceView(map->get(), &srv, srv_cpu_at(slot));
    }
}

// One mip per slice, slice-major texels; drains the queue (level load only).
// `texels` is tight and in subresource order: per array slice, mips 0..mips-1.
// Records the irradiance volumes' textures and rows (created here) on `list`; `staging` as above.
Status record_volumes(ID3D12Device* device, ID3D12GraphicsCommandList* list, std::vector<Tracked>& staging,
                      const VolumeScene& volumes, std::vector<Tracked>& textures, Tracked& rows_buffer) {
    Status     status;
    const auto give_up = [&](const char* why) {
        textures.clear();
        rows_buffer.resource.reset();
        status.add(blocking("RND.VOLUME.ALLOC", why));
        return status;
    };

    std::vector<const VolumeTexture3d*> sources;
    for (const auto& set : volumes.textures) {
        for (const VolumeTexture3d& t : set) sources.push_back(&t);
    }
    sources.push_back(&volumes.shadow_atlas);
    std::vector<D3D12_RESOURCE_DESC> descs;
    for (const VolumeTexture3d* source : sources) {
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE3D;
        desc.Width = source->width;
        desc.Height = source->height;
        desc.DepthOrArraySize = static_cast<UINT16>(source->depth);
        desc.MipLevels = 1;
        desc.Format = static_cast<DXGI_FORMAT>(source->dxgi_format);
        desc.SampleDesc.Count = 1;
        descs.push_back(desc);
    }
    std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> footprints(descs.size());
    std::vector<UINT> rows(descs.size());
    UINT64 staging_bytes = 0;
    for (std::size_t i = 0; i < descs.size(); ++i) {
        UINT64 bytes = 0;
        device->GetCopyableFootprints(&descs[i], 0, 1, 0, &footprints[i], &rows[i], nullptr, &bytes);
        footprints[i].Offset = staging_bytes;
        staging_bytes += (bytes + D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT - 1) & ~UINT64{D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT - 1};
    }
    const UINT64 row_bytes = volumes.candidates.size() * kVolumeRowBytes;
    const UINT64 rows_offset = staging_bytes;
    staging_bytes += row_bytes;

    Tracked upload;
    if (FAILED(create_committed(device, D3D12_HEAP_TYPE_UPLOAD, buffer_desc(staging_bytes, D3D12_RESOURCE_FLAG_NONE),
                                D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, upload))
        || FAILED(create_committed(device, D3D12_HEAP_TYPE_DEFAULT, buffer_desc(row_bytes, D3D12_RESOURCE_FLAG_NONE),
                                   D3D12_RESOURCE_STATE_COPY_DEST, nullptr, rows_buffer))) {
        return give_up("the irradiance-volume textures could not be allocated; volume-lit actors keep the stand-in.");
    }
    textures.resize(descs.size());
    for (std::size_t i = 0; i < descs.size(); ++i) {
        if (FAILED(create_committed(device, D3D12_HEAP_TYPE_DEFAULT, descs[i], D3D12_RESOURCE_STATE_COPY_DEST, nullptr, textures[i]))) {
            return give_up("the irradiance-volume textures could not be allocated; volume-lit actors keep the stand-in.");
        }
    }
    u8*         mapped = nullptr;
    D3D12_RANGE no_read{0, 0};
    if (FAILED(upload.resource->Map(0, &no_read, reinterpret_cast<void**>(&mapped)))) {
        return give_up("the irradiance-volume staging buffer could not be mapped.");
    }
    for (std::size_t i = 0; i < descs.size(); ++i) {
        const VolumeTexture3d& t = *sources[i];
        const std::size_t      tight_row = t.texels.size() / (std::size_t{t.height} * t.depth);
        const UINT64           pitch = footprints[i].Footprint.RowPitch;
        for (u32 z = 0; z < t.depth; ++z) {
            for (u32 y = 0; y < t.height; ++y) {
                std::memcpy(mapped + footprints[i].Offset + (UINT64{z} * rows[i] + y) * pitch,
                            t.texels.data() + (std::size_t{z} * t.height + y) * tight_row, tight_row);
            }
        }
    }
    for (std::size_t v = 0; v < volumes.candidates.size(); ++v) {
        std::memcpy(mapped + rows_offset + v * kVolumeRowBytes, volumes.candidates[v].to_unit.m, sizeof(VolumeMatrix));
        std::memcpy(mapped + rows_offset + v * kVolumeRowBytes + sizeof(VolumeMatrix), volumes.shadow_boxes[v].data(), 16);
    }
    upload.resource->Unmap(0, nullptr);

    for (std::size_t i = 0; i < descs.size(); ++i) {
        D3D12_TEXTURE_COPY_LOCATION dst{};
        dst.pResource = textures[i].get();
        dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        D3D12_TEXTURE_COPY_LOCATION src{};
        src.pResource = upload.get();
        src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        src.PlacedFootprint = footprints[i];
        list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        textures[i].barrier(list, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    }
    list->CopyBufferRegion(rows_buffer.get(), 0, upload.get(), rows_offset, row_bytes);
    rows_buffer.barrier(list, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    staging.push_back(std::move(upload));
    return status;
}

// Records the copy of one texture array's texels into `out` (created here) on `list`. `staging`
// keeps the upload buffer until the list has run.
Status record_texture_array(ID3D12Device* device, ID3D12GraphicsCommandList* list, std::vector<Tracked>& staging,
                            DXGI_FORMAT format, u32 width, u32 height, u32 array_size, const std::vector<u8>& texels,
                            Tracked& out, u32 mips = 1) {
    Status status;
    out.resource.reset();
    D3D12_RESOURCE_DESC desc = texture2d_desc(format, width, height, D3D12_RESOURCE_FLAG_NONE);
    desc.DepthOrArraySize = static_cast<UINT16>(array_size);
    desc.MipLevels = static_cast<UINT16>(mips);
    const u32 slices = array_size * mips;   // subresources
    std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> footprints(slices);
    std::vector<UINT>   row_counts(slices);
    std::vector<UINT64> row_bytes(slices);
    UINT64 texture_bytes = 0;
    device->GetCopyableFootprints(&desc, 0, slices, 0, footprints.data(), row_counts.data(), row_bytes.data(), &texture_bytes);

    Tracked    upload;
    const bool allocated = SUCCEEDED(create_committed(device, D3D12_HEAP_TYPE_UPLOAD, buffer_desc(texture_bytes, D3D12_RESOURCE_FLAG_NONE),
                                                      D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, upload))
                           && SUCCEEDED(create_committed(device, D3D12_HEAP_TYPE_DEFAULT, desc,
                                                         D3D12_RESOURCE_STATE_COPY_DEST, nullptr, out));
    u8*         mapped = nullptr;
    D3D12_RANGE no_read{0, 0};
    if (!allocated || FAILED(upload.resource->Map(0, &no_read, reinterpret_cast<void**>(&mapped)))) {
        out.resource.reset();
        status.add(blocking("RND.GI.ALLOC", "the baked-lighting textures could not be allocated; the level draws unlit."));
        return status;
    }
    UINT64 tight_bytes = 0;
    for (u32 s = 0; s < slices; ++s) tight_bytes += row_counts[s] * row_bytes[s];
    if (tight_bytes != texels.size()) {
        upload.resource->Unmap(0, nullptr);
        out.resource.reset();
        status.add(blocking("RND.GI.ALLOC", "a texture array's texels (" + std::to_string(texels.size()) + " B) are not its tight "
                                                "subresource layout (" + std::to_string(tight_bytes) + " B); it is not drawn."));
        return status;
    }
    UINT64 source = 0;
    for (u32 s = 0; s < slices; ++s) {
        for (UINT row = 0; row < row_counts[s]; ++row) {
            std::memcpy(mapped + footprints[s].Offset + static_cast<UINT64>(row) * footprints[s].Footprint.RowPitch,
                        texels.data() + source, static_cast<std::size_t>(row_bytes[s]));
            source += row_bytes[s];
        }
    }
    upload.resource->Unmap(0, nullptr);

    for (u32 s = 0; s < slices; ++s) {
        D3D12_TEXTURE_COPY_LOCATION dst{};
        dst.pResource = out.get();
        dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        dst.SubresourceIndex = s;
        D3D12_TEXTURE_COPY_LOCATION src{};
        src.pResource = upload.get();
        src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        src.PlacedFootprint = footprints[s];
        list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    }
    out.barrier(list, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    staging.push_back(std::move(upload));
    return status;
}

// The lights keep their specular bit; a surface the specular map law did not shape drops the lobe in
// the shader (scene.hlsl runtime_direct_at), so with the specular map off the lights shade diffuse only.
constexpr bool kPreviewShadesSpecular = true;

// Grows the material-pass buffer to the batch count and their params; a frame only ever writes its own slice.
Status Preview::upload_material_passes(std::size_t param_dwords) {
    Status status;
    const std::size_t rows = materials_.batch_pass.size() + kCanvasPassRows;
    if (rows <= material_passes_capacity_ && param_dwords <= material_params_capacity_) return status;
    // Frames still in flight read the old buffer; it is released once the newest of them is done.
    if (material_passes_buffer_) retired_.emplace_back(std::move(material_passes_buffer_), fence_next_ - 1);
    material_passes_buffer_.resource.reset();
    material_passes_cpu_ = nullptr;
    material_passes_capacity_ = 0;
    material_params_capacity_ = 0;
    const std::size_t capacity = std::max<std::size_t>(rows, 256);
    const std::size_t params = std::max<std::size_t>(param_dwords, 4096);
    D3D12_RANGE       no_read{0, 0};
    if (FAILED(create_committed(device_.get(), D3D12_HEAP_TYPE_UPLOAD,
                                buffer_desc((capacity * sizeof(MaterialPassGpu) + params * sizeof(f32)) * kMaxFramesInFlight, D3D12_RESOURCE_FLAG_NONE),
                                D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, material_passes_buffer_))
        || FAILED(material_passes_buffer_.resource->Map(0, &no_read, reinterpret_cast<void**>(&material_passes_cpu_)))) {
        material_passes_buffer_.resource.reset();
        material_passes_cpu_ = nullptr;
        status.add(blocking("RND.PASSES.ALLOC", "the material-pass buffer could not be allocated; rim lighting and the specular map are not drawn."));
        return status;
    }
    material_passes_capacity_ = capacity;
    material_params_capacity_ = params;
    return status;
}

// Runs once the frame's slot has been waited on: its slice is no longer read by the GPU.
Status Preview::write_batch_layers() {
    Status            status;
    const std::size_t rows = materials_.batch_layers.size();
    if (rows == 0) return status;
    if (rows > batch_layers_capacity_) {
        // Frames still in flight read the old buffer; it is released once the newest of them is done.
        if (batch_layers_buffer_) retired_.emplace_back(std::move(batch_layers_buffer_), fence_next_ - 1);
        batch_layers_buffer_.resource.reset();
        batch_layers_cpu_ = nullptr;
        batch_layers_capacity_ = 0;
        batch_layers_slice_version_.fill(0);
        const std::size_t capacity = std::max<std::size_t>(rows + rows / 4, 256);
        const UINT64      bytes = capacity * sizeof(codecs::MaterialLayerLaws) * kMaxFramesInFlight;
        const D3D12_RANGE no_read{0, 0};
        if (FAILED(create_committed(device_.get(), D3D12_HEAP_TYPE_UPLOAD, buffer_desc(bytes, D3D12_RESOURCE_FLAG_NONE),
                                    D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, batch_layers_buffer_))
            || FAILED(batch_layers_buffer_.resource->Map(0, &no_read, reinterpret_cast<void**>(&batch_layers_cpu_)))) {
            batch_layers_buffer_.resource.reset();
            batch_layers_cpu_ = nullptr;
            status.add(blocking("RND.LAYERS.ALLOC", "the layered materials' buffer could not be allocated; their layers 1-3 draw dark."));
            return status;
        }
        batch_layers_capacity_ = capacity;
    }
    if (batch_layers_slice_version_[frame_index_] != batch_layers_version_) {
        const std::size_t slice = static_cast<std::size_t>(frame_index_) * batch_layers_capacity_ * sizeof(codecs::MaterialLayerLaws);
        std::memcpy(batch_layers_cpu_ + slice, materials_.batch_layers.data(), rows * sizeof(codecs::MaterialLayerLaws));
        batch_layers_slice_version_[frame_index_] = batch_layers_version_;
    }
    return status;
}

Status Preview::upload_runtime_lights() {
    Status status;
    if (runtime_lights_.lights.size() <= runtime_lights_capacity_) return status;
    retire(runtime_lights_buffer_);   // a frame in flight may still read the old buffer
    runtime_lights_cpu_ = nullptr;
    runtime_lights_capacity_ = 0;
    const std::size_t capacity = std::max<std::size_t>(runtime_lights_.lights.size(), 64);
    const UINT64      bytes = capacity * sizeof(RuntimeLightGpu) * kMaxFramesInFlight;
    D3D12_RANGE       no_read{0, 0};
    if (FAILED(create_committed(device_.get(), D3D12_HEAP_TYPE_UPLOAD, buffer_desc(bytes, D3D12_RESOURCE_FLAG_NONE),
                                D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, runtime_lights_buffer_))
        || FAILED(runtime_lights_buffer_.resource->Map(0, &no_read, reinterpret_cast<void**>(&runtime_lights_cpu_)))) {
        runtime_lights_buffer_.resource.reset();
        runtime_lights_cpu_ = nullptr;
        runtime_lights_ = RuntimeLightSet{};
        status.add(blocking("RND.LIGHTS.ALLOC", "the runtime lights' buffer could not be allocated; the level draws without them."));
        return status;
    }
    runtime_lights_capacity_ = capacity;
    return status;
}

void Preview::refresh_document_lights(const model::Document& doc) {
    if (!light_rig_.read(doc, bakes::LightAssignment{}).ok()) return;   // a half-edited light row keeps the last good set
    // --added-prop-mutant punocc-masked: the old behaviour, every PunOcc light masked by the bound map (must-fail).
    static const bool keep_masks = [] {
        std::size_t size = 0;
        return getenv_s(&size, nullptr, 0, "ECHO_PREVIEW_KEEP_PUNOCC") == 0 && size != 0;
    }();
    runtime_lights_ = keep_masks ? pack_runtime_lights(light_rig_.lights(), kPreviewShadesSpecular)
                                 : pack_runtime_lights(unmask_uncovered_punocc(light_rig_.lights(), punocc_covered_), kPreviewShadesSpecular);
    (void)upload_runtime_lights();
}

Status Preview::set_runtime_lights(std::span<const bakes::BakeLight> lights) {
    runtime_lights_ = pack_runtime_lights(lights, kPreviewShadesSpecular);
    runtime_lights_follow_document_ = false;
    light_rig_ = {};
    punocc_covered_ = punocc_light_keys(lights);
    return upload_runtime_lights();
}

Status Preview::set_probe_cubes(std::span<const u8> sidecar) {
    const ProbeScene& probes = lightmaps_.probes;
    const std::size_t expected = std::size_t{probes.probe_count} * codecs::kProbeCubeBytes;
    if (!probes.active || sidecar.size() != expected) {
        return Status({{Severity::Blocking, "BAKE.PROBE.BIND",
                        "set_probe_cubes needs a bound probe scene and a sidecar of " + std::to_string(expected) + " bytes; got "
                            + std::to_string(sidecar.size()) + (probes.active ? "" : " with no probe scene bound") + ".",
                        "set_probe_cubes", {}}});
    }
    drop_staged(staged_probes_);   // these cubes are the newer request
    Status status = wait_for_gpu();
    if (!status.ok()) return status;
    const std::vector<u8> texels(sidecar.begin(), sidecar.end());
    std::lock_guard lock(upload_mutex_);
    if (status = open_upload_list(); !status.ok()) return status;
    std::vector<Tracked> staging;
    Tracked cubes;
    status = record_texture_array(device_.get(), upload_list_.get(), staging, DXGI_FORMAT_BC6H_UF16, kProbeCubeSize, kProbeCubeSize,
                                  probes.probe_count * kProbeCubeFaces, texels, cubes, kProbeCubeMips);
    upload_list_->Close();
    if (!status.ok()) return status;
    ID3D12CommandList* lists[] = {upload_list_.get()};
    d3d12_trace_submit(upload_queue_.get(), "upload list", upload_fence_next_);
    upload_queue_->ExecuteCommandLists(1, lists);
    const u64 target = upload_fence_next_++;
    bool uploaded = SUCCEEDED(upload_queue_->Signal(upload_fence_.get(), target));
    // No fence progress for 3 s, or a lost device: stop rather than wait out a hung GPU.
    if (uploaded) uploaded = echo::gpusafe::wait_fence(upload_fence_.get(), target, upload_event_) == echo::gpusafe::FenceWait::Done;
    if (!uploaded) {
        staging.push_back(std::move(cubes));
        park_upload("the probe cubes' upload", target, std::move(staging));
        return Status({{Severity::Blocking, "RND.SYNC.TIMEOUT", "the probe cubes' upload stopped (no GPU progress for 3 s, or the device was lost).", "set_probe_cubes", {}}});
    }
    probe_cubes_ = std::move(cubes);
    write_probe_srv();
    return status;
}

Status Preview::set_probe_set(std::span<const u8> resource, std::span<const u8> sidecar) {
    const auto refuse = [](std::string why) {
        return Status({{Severity::Blocking, "BAKE.PROBE.BIND", "the bake's own probes cannot be bound: " + why, "set_probe_set", {}}});
    };
    if (!lightmaps_.probes.active) return refuse("no probe scene is bound to take the level's look from.");
    ProbeScene scene = build_probe_scene(resource, {sidecar.begin(), sidecar.end()});
    if (!scene.active) return refuse(scene.why);
    const ProbeScene& bound = lightmaps_.probes;
    scene.world_ambient_spec = bound.world_ambient_spec;
    scene.sg_rough_cutoff = bound.sg_rough_cutoff;
    scene.sg_sharpness = bound.sg_sharpness;
    scene.sg_ambient_spec = bound.sg_ambient_spec;
    scene.cubemap_offset = bound.cubemap_offset;
    scene.cube_texels = {};
    const std::size_t expected = std::size_t{scene.probe_count} * codecs::kProbeCubeBytes;
    if (sidecar.size() != expected) {
        return refuse("the sidecar holds " + std::to_string(sidecar.size()) + " bytes, " + std::to_string(scene.probe_count)
                      + " probes need " + std::to_string(expected) + ".");
    }
    // The set is uploaded over the next frames and bound when its copies have run; a capture frame settles it
    // first. A set still uploading is superseded, so the newest request is the one bound.
    drop_staged(staged_probes_);
    auto job = std::make_unique<StagedUpload>();
    job->kind = StagedUpload::Kind::ProbeSet;
    job->probes = std::move(scene);
    job->probe_texels.assign(sidecar.begin(), sidecar.end());
    Status status = stage_texture(*job, job->cubes, DXGI_FORMAT_BC6H_UF16, kProbeCubeSize, kProbeCubeSize,
                                  job->probes.probe_count * kProbeCubeFaces, kProbeCubeMips, job->probe_texels);
    if (status.ok()) status = start_staged(*job);
    if (status.ok()) staged_probes_ = std::move(job);
    return status;
}

void Preview::retire(Tracked& resource) {
    // The next frame signal covers every list recorded so far, including one still being recorded.
    if (resource) retired_.emplace_back(std::exchange(resource, Tracked{}), fence_next_);
}

// Creates `out` and queues its copy from `texels`; nothing is recorded until advance_staged.
Status Preview::stage_texture(StagedUpload& job, Tracked& out, DXGI_FORMAT format, u32 width, u32 height, u32 array_size,
                              u32 mips, const std::vector<u8>& texels, u64* fnv1a) {
    const auto refuse = [](std::string why) { return Status({blocking("RND.GI.ALLOC", std::move(why))}); };
    if (array_size == 0 || mips == 0) return refuse("a texture array with no subresources is not drawn.");
    D3D12_RESOURCE_DESC desc = texture2d_desc(format, width, height, D3D12_RESOURCE_FLAG_NONE);
    desc.DepthOrArraySize = static_cast<UINT16>(array_size);
    desc.MipLevels = static_cast<UINT16>(mips);
    const u32  subresources = array_size * mips;
    StagedCopy copy;
    copy.footprints.resize(subresources);
    copy.row_counts.resize(subresources);
    copy.row_bytes.resize(subresources);
    copy.source_offsets.resize(subresources);
    device_->GetCopyableFootprints(&desc, 0, subresources, 0, copy.footprints.data(), copy.row_counts.data(), copy.row_bytes.data(),
                                   nullptr);
    UINT64 tight_bytes = 0;
    for (u32 s = 0; s < subresources; ++s) {
        copy.source_offsets[s] = tight_bytes;
        tight_bytes += copy.row_counts[s] * copy.row_bytes[s];
    }
    if (tight_bytes != texels.size()) {
        return refuse("a texture array's texels (" + std::to_string(texels.size()) + " B) are not its tight subresource layout ("
                      + std::to_string(tight_bytes) + " B); it is not drawn.");
    }
    if (FAILED(create_committed(device_.get(), D3D12_HEAP_TYPE_DEFAULT, desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, out))) {
        out.resource.reset();
        return refuse("the baked-lighting textures could not be allocated; the lighting already shown stays.");
    }
    copy.texture = &out;
    copy.texels = &texels;
    copy.fnv1a = fnv1a;
    if (fnv1a != nullptr) *fnv1a = 0xcbf29ce484222325ull;
    job.copies.push_back(std::move(copy));
    return {};
}

// Hashing and copying a whole GI array on one frame is a visible stall; a chunk is what one frame stages.
constexpr UINT64 kStagedUploadBudget = 8ull * 1024 * 1024;

Status Preview::start_staged(StagedUpload& job) {
    UINT64 largest = 0;
    for (const StagedCopy& copy : job.copies) {
        for (std::size_t s = 0; s < copy.footprints.size(); ++s)
            largest = std::max(largest, UINT64{copy.footprints[s].Footprint.RowPitch} * copy.row_counts[s]);
    }
    job.staging_bytes = std::max(kStagedUploadBudget, largest);   // a chunk starts at offset 0, so the largest fits alone
    D3D12_RANGE no_read{0, 0};
    if (FAILED(create_committed(device_.get(), D3D12_HEAP_TYPE_UPLOAD, buffer_desc(job.staging_bytes, D3D12_RESOURCE_FLAG_NONE),
                                D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, job.staging))
        || FAILED(job.staging.resource->Map(0, &no_read, reinterpret_cast<void**>(&job.staging_cpu)))) {
        job.staging.resource.reset();
        job.staging_cpu = nullptr;
        return Status({blocking("RND.GI.ALLOC", "the lighting's staging buffer could not be allocated; the lighting already shown stays.")});
    }
    return {};
}

// Fills the staging buffer with whole subresources, in order, and records their copies on the upload list.
void Preview::record_staged_chunk(StagedUpload& job) {
    ID3D12GraphicsCommandList* list = upload_list_.get();
    UINT64                     cursor = 0;
    while (job.next_copy < job.copies.size()) {
        StagedCopy&                               copy = job.copies[job.next_copy];
        const u32                                 s = copy.next;
        const D3D12_PLACED_SUBRESOURCE_FOOTPRINT& layout = copy.footprints[s];
        constexpr UINT64                          kAlign = D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT;
        const UINT64                              offset = (cursor + kAlign - 1) & ~(kAlign - 1);
        const UINT64                              pitch = layout.Footprint.RowPitch;
        if (offset + pitch * copy.row_counts[s] > job.staging_bytes) break;
        const u8*         source = copy.texels->data() + copy.source_offsets[s];
        const std::size_t row_bytes = static_cast<std::size_t>(copy.row_bytes[s]);
        for (UINT row = 0; row < copy.row_counts[s]; ++row)
            std::memcpy(job.staging_cpu + offset + row * pitch, source + std::size_t{row} * row_bytes, row_bytes);
        if (copy.fnv1a != nullptr) {
            u64&              hash = *copy.fnv1a;
            const std::size_t tight = row_bytes * copy.row_counts[s];
            for (std::size_t i = 0; i < tight; ++i) hash = (hash ^ source[i]) * 0x100000001b3ull;
        }
        D3D12_TEXTURE_COPY_LOCATION dst{};
        dst.pResource = copy.texture->get();
        dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        dst.SubresourceIndex = s;
        D3D12_TEXTURE_COPY_LOCATION src{};
        src.pResource = job.staging.get();
        src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        src.PlacedFootprint = layout;
        src.PlacedFootprint.Offset = offset;
        list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        cursor = offset + pitch * copy.row_counts[s];
        if (++copy.next == copy.footprints.size()) {
            copy.texture->barrier(list, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            ++job.next_copy;
        }
    }
}

// Records the next chunk once the upload queue is idle (the staging buffer and the list's allocator are then free).
// Without `settle` it never waits: a busy queue, or a worker holding upload_mutex_, just means a later frame.
Preview::StagedStep Preview::advance_staged(StagedUpload& job, bool settle) {
    std::unique_lock lock(upload_mutex_, std::defer_lock);
    if (settle) lock.lock();
    else if (!lock.try_lock()) return StagedStep::Pending;
    if (!ensure_upload_queue().ok()) return StagedStep::Failed;
    for (;;) {
        const bool   recorded = job.next_copy == job.copies.size();
        const u64    needed = recorded ? job.last_target : upload_fence_next_ - 1;
        const UINT64 completed = upload_fence_->GetCompletedValue();
        if (completed == UINT64_MAX) return StagedStep::Failed;   // device removed
        if (completed < needed) {
            if (!settle) return StagedStep::Pending;
            // No fence progress for 3 s, or a lost device: give up rather than wait out a hung GPU.
            if (echo::gpusafe::wait_fence(upload_fence_.get(), needed, upload_event_) != echo::gpusafe::FenceWait::Done)
                return StagedStep::Failed;
            continue;
        }
        if (recorded) return StagedStep::Done;
        if (!open_upload_list().ok()) return StagedStep::Failed;
        record_staged_chunk(job);
        upload_list_->Close();
        ID3D12CommandList* lists[] = {upload_list_.get()};
        d3d12_trace_submit(upload_queue_.get(), "upload list", upload_fence_next_);
        upload_queue_->ExecuteCommandLists(1, lists);
        job.last_target = upload_fence_next_++;
        if (FAILED(upload_queue_->Signal(upload_fence_.get(), job.last_target))) return StagedStep::Failed;
        if (!settle) return StagedStep::Pending;
    }
}

// A staged upload that will not be installed: what its recorded copies use is freed once they have run.
void Preview::drop_staged(std::unique_ptr<StagedUpload>& job) {
    if (!job) return;
    std::vector<Tracked> objects;
    objects.push_back(std::move(job->staging));
    for (StagedCopy& copy : job->copies) objects.push_back(std::exchange(*copy.texture, Tracked{}));
    if (job->last_target != 0) park_upload("a superseded lighting upload", job->last_target, std::move(objects));
    job.reset();
}

// ECHO_LIGHTMAP_MUTANT=staged-gi-records-stale: the 6b4327f7d regression (a staged layer-GI install left the old
// placement runs and row records on the GPU; the binding check then stopped the preview), for its must-fail.
static bool staged_gi_records_stale_mutant() {
    static const bool planted = [] {
        char*       value = nullptr;
        std::size_t length = 0;
        if (_dupenv_s(&value, &length, "ECHO_LIGHTMAP_MUTANT") != 0 || !value) return false;
        const bool on = std::strcmp(value, "staged-gi-records-stale") == 0;
        std::free(value);
        return on;
    }();
    return planted;
}

void Preview::install_staged(StagedUpload& job) {
    if (job.kind == StagedUpload::Kind::ProbeSet) {
        retire(probe_cubes_);
        probe_cubes_ = std::move(job.cubes);
        lightmaps_.probes = std::move(job.probes);
        bind_probe_placements(lightmaps_.probes, live_.scene(), lightmaps_.placement_stock_probe);
        lightmap_dirty_[kProbeBoxBuffer] = true;
        lightmap_dirty_[kProbeBuffer] = true;
    } else {
        for (auto [bound, staged] : {std::pair{&lightmap_gi_, &job.gi}, std::pair{&lightmap_dir_occ_, &job.dir_occ},
                                     std::pair{&lightmap_pun_occ_, &job.pun_occ}, std::pair{&lightmap_ao0_, &job.ao0},
                                     std::pair{&lightmap_ao1_, &job.ao1}}) {
            retire(*bound);
            *bound = std::exchange(*staged, Tracked{});
        }
        adopt_gi_arrays(lightmaps_, job.arrays);
        lightmaps_.blocker = GiBlocker::None;
        bind_placements();
        if (lightmaps_.row_records.empty()) lightmaps_.blocker = level_gi_arrays_.blocker;
        else lightmaps_.why.clear();
        // The adopted arrays carry new placement runs and row records: frames since the job started have
        // already uploaded the old ones, so all three go up again.
        if (!staged_gi_records_stale_mutant()) lightmap_dirty_[0] = lightmap_dirty_[1] = true;
        lightmap_dirty_[2] = true;
        overlay_stale_ = true;
    }
    const Status views = swap_lighting_views();
    for (const Diagnostic& d : views.diagnostics()) lightmaps_.diagnostics.push_back(d);
}

// Called at the top of every frame. An interactive frame never waits; a capture settles every staged upload first,
// so it measures what was set, and fails if one cannot finish.
Status Preview::advance_staged_uploads(bool settle) {
    Status status;
    for (std::unique_ptr<StagedUpload>* slot : {&staged_probes_, &staged_gi_}) {
        if (!*slot) continue;
        const StagedStep step = advance_staged(**slot, settle);
        if (step == StagedStep::Pending) continue;
        if (step == StagedStep::Done) {
            const std::unique_ptr<StagedUpload> job = std::move(*slot);
            install_staged(*job);
            continue;
        }
        const bool  probes = (*slot)->kind == StagedUpload::Kind::ProbeSet;
        std::string why = probes ? "the bake's probe set did not upload (no GPU progress for 3 s, or the device was lost); the previous probes stay."
                                 : "the layers' baked lighting did not upload; they draw without it";
        drop_staged(*slot);
        lightmaps_.diagnostics.push_back({Severity::Warning, probes ? "RND.PROBE.UPLOAD" : "RND.GI.LAYER", why, "baked GI", std::nullopt});
        if (settle) status.add(blocking("RND.SYNC.TIMEOUT", std::move(why)));
    }
    return status;
}

// Frames in flight still read the live heap, so changed lighting views go to a fresh heap and the old one retires
// with those frames. Only if no heap can be made does this wait for the GPU and rewrite the views in place.
Status Preview::swap_lighting_views() {
    if (!srv_heap_) return {};
    if (create_srv_heap(static_cast<UINT>(textures_.size()), true).ok()) return {};
    Status status = wait_for_gpu();
    if (!status.ok()) return status;
    write_lightmap_srv();
    write_volume_srvs();
    write_probe_srv();
    return status;
}

Status Preview::set_lightmap_scene(LightmapScene lightmaps) {
    return install_lightmap_scene(prepare_lightmap_scene(std::move(lightmaps)));
}

Status Preview::ensure_upload_queue() {
    if (upload_queue_) return {};
    D3D12_COMMAND_QUEUE_DESC queue_desc{};
    queue_desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    HRESULT hr = device_->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(upload_queue_.put()));
    if (SUCCEEDED(hr)) hr = device_->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(upload_allocator_.put()));
    if (SUCCEEDED(hr)) {
        hr = device_->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, upload_allocator_.get(), nullptr,
                                        IID_PPV_ARGS(upload_list_.put()));
    }
    if (SUCCEEDED(hr)) {
        const std::wstring preview_name = L"preview " + std::to_wstring(instance_id_);
        upload_queue_->SetName((preview_name + L" upload queue").c_str());
        upload_list_->SetName((preview_name + L" upload list").c_str());
        hr = upload_list_->Close();
    }
    if (SUCCEEDED(hr)) hr = device_->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(upload_fence_.put()));
    if (SUCCEEDED(hr) && upload_event_ == nullptr) {
        upload_event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (upload_event_ == nullptr) hr = HRESULT_FROM_WIN32(GetLastError());
    }
    Status status;
    if (FAILED(hr)) {
        upload_list_.reset();
        upload_allocator_.reset();
        upload_fence_.reset();
        upload_queue_.reset();
        status.add(hr_blocking("RND.GI.QUEUE", "creating the baked lighting's upload queue", hr));
    }
    return status;
}

// Every resource an upload-queue list copies from or into: freed only once that list completed on the upload queue.
void Preview::park_upload(const char* what, u64 target, std::vector<Tracked> objects) {
    echo::gpusafe::GpuParking::instance().park(what, echo::gpusafe::fence_progress(upload_fence_.get()), target,
                                               std::make_shared<std::vector<Tracked>>(std::move(objects)));
}

// Opens the upload list for recording, under upload_mutex_. Its allocator is reset only after the upload queue
// completed the allocator's last list: an upload that stalled earlier may still be executing it.
Status Preview::open_upload_list() {
    if (Status status = ensure_upload_queue(); !status.ok()) return status;
    const u64 last = upload_fence_next_ - 1;
    const echo::gpusafe::FenceWait idle =
        last == 0 ? echo::gpusafe::FenceWait::Done : echo::gpusafe::wait_fence(upload_fence_.get(), last, upload_event_);
    if (idle == echo::gpusafe::FenceWait::Lost) {
        return Status({blocking("RND.SYNC.TIMEOUT", "the baked lighting's upload queue was lost with the device; nothing more is uploaded.")});
    }
    if (idle == echo::gpusafe::FenceWait::Stalled) {
        // The stalled list keeps its allocator; recording goes to a new allocator and list.
        struct Recorder {
            Com<ID3D12CommandAllocator>    allocator;
            Com<ID3D12GraphicsCommandList> list;
        };
        echo::gpusafe::GpuParking::instance().park("the upload queue's command allocator", echo::gpusafe::fence_progress(upload_fence_.get()),
                                                   last, std::make_shared<Recorder>(Recorder{std::move(upload_allocator_), std::move(upload_list_)}));
    }
    HRESULT hr = upload_allocator_ ? upload_allocator_->Reset()
                                   : device_->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(upload_allocator_.put()));
    if (SUCCEEDED(hr)) {
        hr = upload_list_ ? upload_list_->Reset(upload_allocator_.get(), nullptr)
                          : device_->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, upload_allocator_.get(), nullptr,
                                                       IID_PPV_ARGS(upload_list_.put()));
    }
    if (FAILED(hr)) return Status({hr_blocking("RND.GI.QUEUE", "opening the baked lighting's upload list", hr)});
    return {};
}

std::shared_ptr<PreparedLightmaps> Preview::prepare_lightmap_scene(LightmapScene lightmaps) {
    auto       prepared = std::make_shared<PreparedLightmaps>();
    Status&    status = prepared->status;
    const auto finish = [&](bool upload_failed) {
        prepared->level_arrays = take_gi_arrays(lightmaps);
        prepared->upload_failed = upload_failed;
        prepared->lightmaps = std::move(lightmaps);
        return prepared;
    };
    for (const Diagnostic& d : lightmaps.diagnostics) status.add(d);
    // The lightmap, volumes and probes are uploaded independently: a level without GI keeps the other two.
    if (!lightmaps.active() && !lightmaps.volumes.active() && !lightmaps.probes.active) return finish(false);

    std::lock_guard lock(upload_mutex_);
    if (Status opened = open_upload_list(); !opened.ok()) {
        for (const Diagnostic& d : opened.diagnostics()) status.add(d);
        return finish(true);
    }
    ID3D12GraphicsCommandList* list = upload_list_.get();
    std::vector<Tracked>       staging;
    if (lightmaps.active()) {
        lightmaps.gi_uploaded_fnv1a = 0xcbf29ce484222325ull;
        for (u8 b : lightmaps.gi_texels) lightmaps.gi_uploaded_fnv1a = (lightmaps.gi_uploaded_fnv1a ^ b) * 0x100000001b3ull;
        const Status gi = record_texture_array(device_.get(), list, staging, static_cast<DXGI_FORMAT>(lightmaps.gi_format),
                                               lightmaps.gi_width, lightmaps.gi_height, lightmaps.gi_slices, lightmaps.gi_texels,
                                               prepared->gi);
        for (const Diagnostic& d : gi.diagnostics()) status.add(d);
        if (!prepared->gi) lightmaps.blocker = GiBlocker::NoGiPage;
    }
    if (lightmaps.active()) {
        const std::pair<OcclusionMap*, Tracked*> occlusion[] = {{&lightmaps.dir_occ, &prepared->dir_occ}, {&lightmaps.pun_occ, &prepared->pun_occ},
                                                                {&lightmaps.ao0, &prepared->ao0}, {&lightmaps.ao1, &prepared->ao1}};
        for (const auto& [map, target] : occlusion) {
            if (!map->bound()) continue;
            const Status uploaded = record_texture_array(device_.get(), list, staging, static_cast<DXGI_FORMAT>(map->format), map->width,
                                                         map->height, map->slices, map->texels, *target);
            for (const Diagnostic& d : uploaded.diagnostics()) status.add(d);
        }
    }
    for (const Diagnostic& d : lightmaps.volumes.diagnostics) status.add(d);
    if (lightmaps.volumes.active()) {
        const Status volumes = record_volumes(device_.get(), list, staging, lightmaps.volumes, prepared->volume_textures,
                                              prepared->volume_rows);
        for (const Diagnostic& d : volumes.diagnostics()) status.add(d);
    }
    if (lightmaps.probes.active) {
        const ProbeScene& probes = lightmaps.probes;
        const Status cubes = record_texture_array(device_.get(), list, staging, DXGI_FORMAT_BC6H_UF16, kProbeCubeSize, kProbeCubeSize,
                                                  probes.probe_count * kProbeCubeFaces, probes.cube_texels, prepared->probe_cubes,
                                                  kProbeCubeMips);
        for (const Diagnostic& d : cubes.diagnostics()) status.add(d);
        lightmaps.probes.cube_texels = {};
    }
    list->Close();
    ID3D12CommandList* lists[] = {list};
    d3d12_trace_submit(upload_queue_.get(), "upload list", upload_fence_next_);
    upload_queue_->ExecuteCommandLists(1, lists);
    const u64 target = upload_fence_next_++;
    bool      uploaded = SUCCEEDED(upload_queue_->Signal(upload_fence_.get(), target));
    // Nothing waits on this thread but the bind; the bound only catches a GPU that stopped.
    // No fence progress for 3 s, or a lost device: stop rather than wait out a hung GPU.
    if (uploaded) uploaded = echo::gpusafe::wait_fence(upload_fence_.get(), target, upload_event_) == echo::gpusafe::FenceWait::Done;
    if (!uploaded) {
        status.add(blocking("RND.SYNC.TIMEOUT", "the baked lighting's upload stopped (no GPU progress for 3 s, or the device was lost); the level draws unlit."));
        for (Tracked* written : {&prepared->gi, &prepared->dir_occ, &prepared->pun_occ, &prepared->ao0, &prepared->ao1,
                                 &prepared->probe_cubes, &prepared->volume_rows})
            staging.push_back(std::move(*written));
        for (Tracked& volume : prepared->volume_textures) staging.push_back(std::move(volume));
        prepared->volume_textures.clear();
        park_upload("the baked lighting's upload", target, std::move(staging));
        return finish(true);
    }
    if (!prepared->volume_textures.empty()) {
        lightmaps.volumes.uploaded_fnv1a = volume_texels_fnv1a(lightmaps.volumes);
        for (auto& set : lightmaps.volumes.textures) {
            for (VolumeTexture3d& t : set) t.texels = {};
        }
    }
    return finish(false);
}

Status Preview::install_lightmap_scene(std::shared_ptr<PreparedLightmaps> prepared) {
    if (prepared == nullptr) return Status({blocking("RND.GI.PREPARED", "no prepared lighting was given to install.")});
    // Runs on the UI thread and never waits for the GPU: what frames in flight still read is retired with them,
    // and the views move to a fresh heap. Uploads staged for the lighting this replaces are dropped.
    drop_staged(staged_gi_);
    drop_staged(staged_probes_);
    Status status;
    for (const Diagnostic& d : prepared->status.diagnostics()) status.add(d);
    for (Tracked* bound : {&lightmap_gi_, &lightmap_dir_occ_, &lightmap_pun_occ_, &lightmap_ao0_, &lightmap_ao1_, &volume_rows_, &probe_cubes_})
        retire(*bound);
    for (Tracked& volume : volume_textures_) retire(volume);
    volume_textures_.clear();
    runtime_lights_ = kPreviewRuntimeLightsByDefault ? pack_runtime_lights(prepared->lightmaps.runtime_lights, kPreviewShadesSpecular)
                                                     : RuntimeLightSet{};
    punocc_covered_ = punocc_light_keys(prepared->lightmaps.runtime_lights);
    runtime_lights_follow_document_ = kPreviewRuntimeLightsByDefault;
    light_rig_ = {};
    const Status lights = upload_runtime_lights();
    for (const Diagnostic& d : lights.diagnostics()) status.add(d);
    for (u32 b = 0; b < kLightmapBuffers; ++b) {
        retire(lightmap_buffers_[b]);
        lightmap_capacity_[b] = 0;
        lightmap_dirty_[b] = false;
    }
    lightmaps_ = LightmapScene{};
    level_gi_arrays_ = LightmapScene{};
    overlay_stale_ = true;
    decals_ = std::move(prepared->lightmaps.decals);
    const auto done = [&] {
        const Status views = swap_lighting_views();
        for (const Diagnostic& d : views.diagnostics()) status.add(d);
        bind_decal_textures();
        return status;
    };
    if (prepared->upload_failed) return done();

    lightmap_gi_ = std::move(prepared->gi);
    lightmap_dir_occ_ = std::move(prepared->dir_occ);
    lightmap_pun_occ_ = std::move(prepared->pun_occ);
    lightmap_ao0_ = std::move(prepared->ao0);
    lightmap_ao1_ = std::move(prepared->ao1);
    volume_textures_ = std::move(prepared->volume_textures);
    volume_rows_ = std::move(prepared->volume_rows);
    probe_cubes_ = std::move(prepared->probe_cubes);
    lightmaps_ = std::move(prepared->lightmaps);
    level_gi_arrays_ = std::move(prepared->level_arrays);
    overlay_stale_ = true;
    rebind_lightmaps(nullptr, false);   // the placements may have been renumbered since it was built
    apply_layer_gi();
    lightmap_dirty_[2] = true;
    if (lightmaps_.probes.active) lightmap_dirty_[kProbeBoxBuffer] = true;
    return done();
}

constexpr UINT64 kDecalRecordsBytes = UINT64{kDecalMaxPerCluster} * kDecalRecordBytes;
static_assert(kDecalRecordsBytes == 65536, "scene.hlsl's DECAL_CLUSTERS_OFFSET");

// Each decal row's five textures as material_maps indices: a texture the level already holds is shared, the
// rest are loaded and appended. A row with any texture that did not load stays uninstalled, as CDecalCS drops it.
void Preview::bind_decal_textures() {
    decal_slots_.assign(decals_.rows.size(), {});
    if (decals_.rows.empty()) return;
    std::unordered_map<u64, u32> held;
    for (std::size_t t = 0; t < materials_.textures.size(); ++t) held.emplace(materials_.textures[t].asset, static_cast<u32>(t));
    std::vector<u64>        missing;
    std::unordered_set<u64> asked;
    for (const codecs::DecalRow& row : decals_.rows) {
        for (const u64 asset : row.textures) {
            if (!held.contains(asset) && asked.insert(asset).second) missing.push_back(asset);
        }
    }
    if (!missing.empty() && asset_sources_.materials.textures != nullptr) {
        MaterialScene          loaded;
        const std::vector<u32> slots = load_textures(missing, asset_sources_.materials, loaded);
        const std::size_t      first_new = materials_.textures.size();
        for (TextureUpload& upload : loaded.textures) materials_.textures.push_back(std::move(upload));
        textures_.resize(materials_.textures.size());
        if (materials_.textures.size() > first_new && !create_srv_heap(static_cast<UINT>(textures_.size())).ok()) {
            materials_.textures.resize(first_new);
            textures_.resize(first_new);
        } else {
            create_new_textures(first_new);
            for (std::size_t i = 0; i < missing.size(); ++i) {
                if (slots[i] != MaterialScene::kNoTexture) held.emplace(missing[i], static_cast<u32>(first_new + slots[i]));
            }
        }
    }
    for (std::size_t r = 0; r < decals_.rows.size(); ++r) {
        for (u32 k = 0; k < kDecalTextures; ++k) {
            const auto found = held.find(decals_.rows[r].textures[k]);
            decal_slots_[r][k] = found != held.end() && textures_[found->second] ? found->second : kDecalNoTexture;
        }
    }
}

Status Preview::ensure_decal_buffer(const DecalClusterGrid& grid) {
    Status       status;
    const UINT64 slice = (kDecalRecordsBytes + UINT64{grid.words()} * 4 + 255) & ~UINT64{255};
    if (slice <= decal_slice_bytes_) return status;
    // Frames still in flight read the old buffer; it is released once the newest of them is done.
    if (decal_buffer_) retired_.emplace_back(std::move(decal_buffer_), fence_next_ - 1);
    decal_cpu_ = nullptr;
    decal_slice_bytes_ = 0;
    D3D12_RANGE no_read{0, 0};
    if (FAILED(create_committed(device_.get(), D3D12_HEAP_TYPE_UPLOAD, buffer_desc(slice * kMaxFramesInFlight, D3D12_RESOURCE_FLAG_NONE),
                                D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, decal_buffer_))
        || FAILED(decal_buffer_.resource->Map(0, &no_read, reinterpret_cast<void**>(&decal_cpu_)))) {
        decal_buffer_.resource.reset();
        decal_cpu_ = nullptr;
        status.add(blocking("RND.DECALS.ALLOC", "the decal buffer could not be allocated; the level draws without its decals."));
        return status;
    }
    decal_slice_bytes_ = slice;
    return status;
}

// The frame's SGDecal records and clusters into this frame's slice. Only the mask words, and the bit words of
// clusters a mask names, are ever read, so the rest of the slice may hold an older frame's words.
void Preview::write_decal_frame(const DecalView& view, FrameConstants& constants) {
    if (!decals_.active()) return;
    for (auto& slots : decal_slots_) {
        for (u32& slot : slots) {
            if (slot != kDecalNoTexture && (slot >= textures_.size() || !textures_[slot])) slot = kDecalNoTexture;
        }
    }
    build_decal_frame(decals_, decal_slots_, view, decal_frame_);
    if (decal_frame_.records.empty() || !ensure_decal_buffer(decal_frame_.grid).ok()) return;
    u8* const       slice = decal_cpu_ + frame_index_ * decal_slice_bytes_;
    u8* const       words = slice + kDecalRecordsBytes;
    const u32       masks = decal_frame_.grid.elem_masks_offset();
    const u32*      clusters = decal_frame_.clusters.data();
    std::memcpy(slice, decal_frame_.records.data(), decal_frame_.records.size() * kDecalRecordBytes);
    std::memcpy(words + std::size_t{masks} * 4, clusters + masks, std::size_t{decal_frame_.grid.clusters()} * 4);
    for (const u32 cluster : decal_frame_.touched) {
        const std::size_t at = std::size_t{cluster} * kDecalClusterWords;
        std::memcpy(words + at * 4, clusters + at, kDecalClusterWords * 4);
    }
    constants.decal_max_per_cluster = kDecalMaxPerCluster;
    constants.decal_elem_masks_offset = masks;
    constants.decal_cluster_x = decal_frame_.grid.x;
    constants.decal_cluster_xy = decal_frame_.grid.xy();
    constants.decal_range[0] = kDecalClusterRangeMin;
    constants.decal_range[1] = kDecalClusterRangeMax;
}

// Re-resolves every placement's rows by nodeid after the placements were renumbered. With a
// Document, lit-as follows it (a new duplicate takes its source's rows), and with tables_changed the
// Document's table and pool are re-read: an added foreign or imported prop brought rows of its own.
void Preview::bind_placements() {
    if (!lightmaps_.active()) {
        live_.resolve_unbaked_fallback({});
        return;
    }
    const auto layer_of = [this](u32 p) { return live_.layer_of(p); };
    bind_lightmap_placements(lightmaps_, live_.scene(), live_.mesh(), layer_of);
    if (live_.resolve_unbaked_fallback(lightmaps_.placement_baked)) bind_lightmap_placements(lightmaps_, live_.scene(), live_.mesh(), layer_of);
}

void Preview::rebind_lightmaps(const model::Document* doc, bool tables_changed) {
    if (lightmaps_.active() && doc != nullptr) {
        std::vector<u8> table;
        std::vector<u8> pool;
        std::string     why;
        const std::size_t pool_before = lightmaps_.uv_pool.size();
        if (lightmaps_.baked_tables) {
            // A bound bake keeps its own tables: re-read against the placements as they are now.
            if (read_baked_lightmap_tables(lightmaps_, *doc, *lightmaps_.baked_tables, why))
                lightmap_dirty_[2] |= lightmaps_.uv_pool.size() != pool_before;
        } else if (tables_changed && document_lightmap_tables(*doc, table, pool)
                   && read_lightmap_tables(lightmaps_, *doc, table, std::move(pool), why)) {
            lightmap_dirty_[2] |= lightmaps_.uv_pool.size() != pool_before;
        } else {
            lightmaps_.binding.lit_as = codecs::lightmap_row_sources(*doc, lightmaps_.binding.table);
        }
    }
    bind_placements();
    bind_volume_placements(lightmaps_.volumes, live_.scene(), live_.mesh());
    if (lightmaps_.probes.active) bind_probe_placements(lightmaps_.probes, live_.scene(), lightmaps_.placement_stock_probe);
    lightmap_dirty_[0] = lightmap_dirty_[1] = lightmap_dirty_[kVolumeBuffer] = lightmap_dirty_[kProbeBuffer] = true;
}

static_assert(LiveScene::kNone == kNoLayer);

// Each shown layer draws with its own level's baked lighting: its pages are appended to a copy of the open level's
// arrays, which are uploaded again, and its placements resolve through its own tables. The level's own bake (a bound
// selective rebake included) is untouched: its sets keep their slices and its records their pool offsets.
void Preview::apply_layer_gi() {
    drop_staged(staged_gi_);   // rebuilt from the current layers; an older upload would install stale arrays
    bool wanted = false;
    for (const LiveScene::LayerScene& layer : live_.layers()) wanted |= layer.lightmaps != nullptr;
    if ((!wanted && lightmaps_.layer_gi.empty()) || !lightmaps_.ambient_read) return;
    lightmaps_.blocker = level_gi_arrays_.blocker;
    lightmaps_.why = level_gi_arrays_.why;
    LightmapScene arrays;
    if (wanted) {
        std::vector<LayerLightmaps> sources;
        for (const LiveScene::LayerScene& layer : live_.layers()) {
            if (layer.lightmaps != nullptr) sources.push_back({layer.lightmaps.get(), layer.layer});
        }
        arrays = merge_layer_lightmaps(level_gi_arrays_, sources);
        for (Diagnostic& d : arrays.diagnostics) lightmaps_.diagnostics.push_back(std::move(d));
        arrays.diagnostics.clear();
    }
    if (arrays.layer_gi.empty()) {
        // The uploaded arrays start with the level's sets, so its records still address them.
        lightmaps_.layer_gi.clear();
        append_layer_pools(lightmaps_);
        lightmap_dirty_[2] = true;
        return;
    }
    arrays.blocker = GiBlocker::None;
    // The merged arrays repeat the level's own, so this can be most of the level's GI: it is staged over the next
    // frames (install_staged) while the level keeps drawing what is bound now. Until then the layers draw
    // without GI: their old records may name layers that are gone.
    lightmaps_.layer_gi.clear();
    append_layer_pools(lightmaps_);
    lightmap_dirty_[2] = true;
    auto job = std::make_unique<StagedUpload>();
    job->kind = StagedUpload::Kind::LayerGi;
    job->arrays = std::move(arrays);
    LightmapScene& staged = job->arrays;
    Status status = stage_texture(*job, job->gi, static_cast<DXGI_FORMAT>(staged.gi_format), staged.gi_width, staged.gi_height,
                                  staged.gi_slices, 1, staged.gi_texels, &staged.gi_uploaded_fnv1a);
    if (status.ok()) {
        // An occlusion map that cannot be staged is left out, as the synchronous upload always did.
        const std::pair<const OcclusionMap*, Tracked*> occlusion[] = {{&staged.dir_occ, &job->dir_occ}, {&staged.pun_occ, &job->pun_occ},
                                                                      {&staged.ao0, &job->ao0}, {&staged.ao1, &job->ao1}};
        for (const auto& [map, target] : occlusion) {
            if (map->bound())
                (void)stage_texture(*job, *target, static_cast<DXGI_FORMAT>(map->format), map->width, map->height, map->slices, 1, map->texels);
        }
        status = start_staged(*job);
    }
    if (!status.ok()) {
        drop_staged(job);
        lightmaps_.diagnostics.push_back({Severity::Warning, "RND.GI.LAYER", "the layers' baked lighting did not upload; they draw without it",
                                          "baked GI", std::nullopt});
        return;
    }
    staged_gi_ = std::move(job);
}

void Preview::write_probe_srv() {
    if (!srv_heap_) return;
    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.Format = DXGI_FORMAT_BC6H_UF16;
    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBEARRAY;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.TextureCubeArray.MipLevels = kProbeCubeMips;
    srv.TextureCubeArray.NumCubes = probe_cubes_ ? lightmaps_.probes.probe_count : 1;
    device_->CreateShaderResourceView(probe_cubes_ ? probe_cubes_.get() : nullptr, &srv, srv_cpu_at(kSrvProbeCubes));
}

// Every placement re-picks through static_probe_word: a stock static keeps its row's byte until its origin moves.
void Preview::rebind_moved_probes(const LiveScene::Dirty& dirty) {
    if (!lightmaps_.probes.active || (!dirty.all_meshes && dirty.meshes.empty())) return;
    bind_probe_placements(lightmaps_.probes, live_.scene(), lightmaps_.placement_stock_probe);
    lightmap_dirty_[kProbeBuffer] = true;
}

void Preview::write_volume_srvs() {
    if (!srv_heap_) return;
    const std::size_t irradiance = volume_textures_.empty() ? 0 : volume_textures_.size() - 1;
    for (UINT i = 0; i < kSrvVolumeCount; ++i) {
        const bool atlas = i == kSrvVolumeIrradiance;
        D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
        srv.Format = atlas ? DXGI_FORMAT_R32G32_FLOAT : DXGI_FORMAT_R11G11B10_FLOAT;
        srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D;
        srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srv.Texture3D.MipLevels = 1;
        ID3D12Resource* texture = atlas ? (volume_textures_.empty() ? nullptr : volume_textures_.back().get())
                                        : (i < irradiance ? volume_textures_[i].get() : nullptr);
        device_->CreateShaderResourceView(texture, &srv, srv_cpu_at(kSrvVolumeFirst + i));
    }
}

// The level's k_irradiance 3-D textures and k_irradiance_transform rows, copied once per level
// load and drained, as the lightmap is. The CPU texels are released after the copy.

// A moved placement re-picks its volume (the engine re-queries every update); a rebuild
// re-picks them all. Only a changed pick re-uploads the index buffer.
void Preview::rebind_moved_volumes(const LiveScene::Dirty& dirty, std::span<const GpuInstance> meshes) {
    VolumeScene& volumes = lightmaps_.volumes;
    if (!volumes.active()) return;
    if (dirty.all_meshes) {
        bind_volume_placements(volumes, live_.scene(), live_.mesh());
        lightmap_dirty_[kVolumeBuffer] = true;
        return;
    }
    for (const u32 slot : dirty.meshes) {
        if (slot < meshes.size() && rebind_volume_placement(volumes, live_.scene(), meshes[slot].pad)) {
            lightmap_dirty_[kVolumeBuffer] = true;
        }
    }
}


Status Preview::record_lightmap_uploads(ID3D12GraphicsCommandList* list, FrameSlot& slot, UINT64& cursor) {
    Status status;
    const std::span<const u32> data[kLightmapBuffers] = {
        lightmaps_.placement_rows, lightmaps_.row_records, lightmaps_.uv_pool, lightmaps_.volumes.placement_volume,
        lightmaps_.probes.placement_probe,
        {reinterpret_cast<const u32*>(lightmaps_.probes.boxes.data()), lightmaps_.probes.boxes.size() * 8}};
    for (u32 b = 0; b < kLightmapBuffers; ++b) {
        if (!lightmap_dirty_[b]) continue;
        lightmap_dirty_[b] = false;
        const UINT64 bytes = data[b].size_bytes();
        Tracked&     buffer = lightmap_buffers_[b];
        if (!buffer || bytes > lightmap_capacity_[b]) {
            // Frames still in flight read the old buffer; it is released once the newest of them is done.
            if (buffer) retired_.emplace_back(std::move(buffer), fence_next_ - 1);
            const UINT64 capacity = std::max<UINT64>(bytes + bytes / 4, 256);
            if (FAILED(create_committed(device_.get(), D3D12_HEAP_TYPE_DEFAULT, buffer_desc(capacity, D3D12_RESOURCE_FLAG_NONE),
                                        D3D12_RESOURCE_STATE_COPY_DEST, nullptr, buffer))) {
                buffer.resource.reset();
                lightmap_capacity_[b] = 0;
                status.add(blocking("RND.GI.ALLOC", "a baked-GI binding buffer could not be allocated."));
                return status;
            }
            lightmap_capacity_[b] = capacity;
        }
        if (bytes == 0) continue;
        buffer.barrier(list, D3D12_RESOURCE_STATE_COPY_DEST);
        std::memcpy(slot.upload_cpu + cursor, data[b].data(), static_cast<std::size_t>(bytes));
        list->CopyBufferRegion(buffer.get(), 0, slot.upload.get(), cursor, bytes);
        buffer.barrier(list, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        cursor += (bytes + 255) & ~UINT64{255};
        stats_.upload_bytes += bytes;
    }
    return status;
}

void Preview::select(std::size_t actor_index) {
    const SceneData& scene = live_.scene();
    if (actor_index < scene.actor_ids.size()) {
        const ActorId id = scene.actor_ids[actor_index];
        live_.set_selection(std::span<const ActorId>(&id, 1));
    } else {
        live_.set_selection({});
    }
}

void Preview::set_selection(std::span<const ActorId> actors) { live_.set_selection(actors); }
void Preview::set_stale_hatch(std::span<const ActorId> actors) { live_.set_hatch(actors); }
void Preview::set_unbaked_fallback(std::span<const ActorId> actors) {
    if (live_.set_unbaked_fallback(actors)) rebind_lightmaps(nullptr, false);
}
void Preview::set_probe_lit(std::span<const ActorId> actors, u16 light_mask) {
    if (live_.set_probe_lit(actors, light_mask)) rebind_lightmaps(nullptr, false);
}
void Preview::set_layers(std::vector<LiveScene::LayerScene> layers) {
    live_.set_layers(std::move(layers));
    extend_library(false);
    apply_layer_gi();
    rebind_lightmaps(nullptr, false);
    sync_live_counters();
    // The plan reads every mesh: made here, behind the opening card for a map that opens, it is not in the next frame.
    if (residency_batches_ != live_.mesh().batches.size()) start_texture_streaming();
}
void Preview::set_face_overlay(FaceOverlay overlay) {
    if (overlay == face_overlay_) return;
    face_overlay_ = std::move(overlay);
    face_overlay_stale_ = true;
}

bool Preview::set_instance_world(ActorId actor, const Mat4& world) {
    const bool known = live_.set_actor_world(actor, affine_from_mat4(world));
    sync_live_counters();
    return known;
}

// A value or a map of a material: no model, table or light can read differently. A resource that's gone could be any.
static bool only_dresses(const model::Document& doc, ResourceId id) {
    const model::Resource* r = model::find_resource(doc, id);
    return r != nullptr && (r->kind == model::ResourceKind::Material || r->kind == model::ResourceKind::MaterialEdit || r->kind == model::ResourceKind::Texture);
}

void Preview::apply_deltas(std::span<const model::SceneDelta> deltas, const model::Document& doc) {
    if (!decals_.rows.empty()) refresh_decal_poses(decals_, doc);
    bool                 structural = false;
    bool                 resources = false;
    bool                 look = false;
    bool                 lights_edited = false;
    bool                 reset = false;
    std::vector<ActorId> moved;
    std::vector<ResourceId> changed_resources;
    for (const model::SceneDelta& delta : deltas) {
        switch (delta.kind) {
            case model::DeltaKind::TransformChanged:
                moved.push_back(delta.actor);
                break;
            case model::DeltaKind::Reset:
                reset = true;
                [[fallthrough]];
            case model::DeltaKind::ActorAdded:
            case model::DeltaKind::ActorRemoved:
            case model::DeltaKind::ComponentChanged:
                structural = true;
                break;
            // A new resource may be the asset a marker placement was waiting for.
            case model::DeltaKind::ResourceChanged:
                resources = true;
                changed_resources.push_back(delta.resource);
                break;
            // The grade arrives through set_look(); k_world_ambient is the GI's and is read here.
            case model::DeltaKind::LookChanged:
                look = true;
                break;
            case model::DeltaKind::LevelChanged:
                break;
            case model::DeltaKind::LightChanged:
                lights_edited = true;
                break;
            // Slots are not drawn; the delete or undo that shifted them also sent ActorRemoved/ActorAdded.
            case model::DeltaKind::SlotsShifted:
                break;
        }
    }
    const u64 revision = live_.scene().revision + 1;
    if (structural) {
        live_.rebuild_structure(doc, revision);
        rest_streaming_ = 2;
    } else if (!moved.empty()) {
        live_.update_transforms(moved, doc, revision);
    }
    // Before anything decodes: the catalogue must not serve an edited material's old bytes.
    MaterialCatalogue* catalogue = asset_sources_.materials.materials;
    const ChangedAssets changed_assets =
        catalogue != nullptr && (resources || reset) ? catalogue->forget_changed(changed_resources, reset) : ChangedAssets{};
    ShaderSetLink*  link = asset_sources_.materials.link;
    StaticInstances linked_before;
    const bool shapes = std::ranges::any_of(changed_resources, [&](ResourceId id) { return !only_dresses(doc, id); });
    if (shapes && link != nullptr && link->ready()) linked_before = link->table();
    // A Document-derived model whose bytes changed stops drawing its old geometry; extend_library decodes the new.
    std::vector<u64> changed_models;
    if ((resources || reset) && asset_sources_.mesh.statics != nullptr) {
        changed_models = asset_sources_.mesh.statics->changed_assets(changed_resources, reset);
        live_.retire_assets(changed_models);
    }
    if (structural || shapes || !changed_models.empty()) extend_library(shapes || !changed_models.empty());
    stats_.model_replacements += live_.count_drawn_assets(changed_models);
    // A material pick, its undo and its redo change only the level's shaderset table.
    if (shapes && link != nullptr) relink_changed_models(linked_before);
    if (!changed_assets.empty()) patch_materials(changed_assets);
    if (structural || shapes || !changed_models.empty()) rebind_lightmaps(&doc, shapes || !changed_models.empty());
    // A light rides the actor it is attached to: a drag moves it, an edit may retune it.
    // Until a read succeeds no actor is known not to carry one.
    const bool lights_dirty = structural || shapes || lights_edited || std::any_of(moved.begin(), moved.end(), [&](ActorId id) {
                                  return !light_rig_.ready() || light_rig_.owns_light(id);
                              });
    if (runtime_lights_follow_document_ && lights_dirty) refresh_document_lights(doc);
    std::string why;
    if (look && lightmaps_.active()) document_world_ambient(doc, lightmaps_.world_ambient, why);
    if (look && lightmaps_.volumes.active()) {
        document_volume_look(doc, lightmaps_.volumes.world_ambient_irradiance, lightmaps_.volumes.ggx_irradiance_intensity, why);
    }
    sync_live_counters();
}

// Decodes only the assets an edit introduced, one probe placement each, and appends them to the
// library; the GPU copies ride the next frame (record_library_uploads). No drain, no level rebuild.
void Preview::extend_library(bool retry_tried) {
    const MeshSources& sources = asset_sources_.mesh;
    if (sources.statics == nullptr && sources.dynamics == nullptr) return;
    const std::vector<SceneClass> classes = live_.take_unresolved_assets(retry_tried);
    if (classes.empty()) return;

    std::unordered_map<u64, ShaderSetLink*> layer_link;
    const auto class_key = [](const SceneClass& c) { return c.key ^ (static_cast<u64>(c.kind) * 0x9E3779B97F4A7C15ull); };
    for (const LiveScene::LayerScene& layer : live_.layers()) {
        if (!layer.link) continue;
        for (const SceneClass& c : layer.scene.classes) layer_link.try_emplace(class_key(c), layer.link.get());
    }
    std::vector<std::pair<ShaderSetLink*, std::vector<SceneClass>>> by_link;
    for (const SceneClass& c : classes) {
        const auto      found = layer_link.find(class_key(c));
        ShaderSetLink*  link = found != layer_link.end() ? found->second : asset_sources_.materials.link;
        const auto      group = std::ranges::find(by_link, link, [](const auto& g) { return g.first; });
        if (group != by_link.end()) group->second.push_back(c);
        else by_link.push_back({link, {c}});
    }
    for (const auto& [link, group] : by_link) extend_library_from(group, link);
}

void Preview::extend_library_from(std::span<const SceneClass> classes, ShaderSetLink* link) {
    const MeshSources& sources = asset_sources_.mesh;
    SceneData probe;
    probe.classes.assign(classes.begin(), classes.end());
    probe.instances.resize(classes.size());
    for (u32 c = 0; c < classes.size(); ++c) {
        GpuInstance& inst = probe.instances[c];
        inst.world[0] = inst.world[5] = inst.world[10] = 1.f;
        inst.klass = c;
        inst.pad = c;
    }
    MeshScene extra = build_mesh_scene(probe, sources);
    if (extra.batches.empty()) return;

    const u32  batches = static_cast<u32>(extra.batches.size());
    const bool textured = !materials_.batch_mode.empty() && materials_.batch_mode.size() == live_.mesh().batches.size();
    MaterialScene extra_materials;
    MaterialSources materials = asset_sources_.materials;
    materials.link = link;
    if (textured && materials.materials != nullptr && materials.textures != nullptr) {
        // The open level's table follows the Document's edits; a layer's is read-only and stays open.
        if (link != nullptr && link == asset_sources_.materials.link) link->open();
        extra_materials = build_material_scene(extra, materials);
    }
    live_.extend_library(classes, std::move(extra));
    if (textured) append_materials(std::move(extra_materials), batches);
}

void Preview::append_materials(MaterialScene extra, u32 batches) {
    const std::size_t first = materials_.batch_mode.size();
    materials_.batches += batches;
    materials_.batch_texture.insert(materials_.batch_texture.end(), batches, MaterialScene::kNoTexture);
    materials_.batch_mode.insert(materials_.batch_mode.end(), batches, ShadeMode::Flat);
    materials_.batch_source.insert(materials_.batch_source.end(), batches, BaseColourSource{});
    materials_.batch_law.insert(materials_.batch_law.end(), batches, codecs::MaterialLawParams{});
    materials_.batch_layers.insert(materials_.batch_layers.end(), batches, codecs::MaterialLayerLaws{});
    ++batch_layers_version_;
    materials_.batch_emissive_texture.insert(materials_.batch_emissive_texture.end(), batches,
                                             MaterialScene::kNoTexture);
    materials_.batch_pass.insert(materials_.batch_pass.end(), batches, BatchPass{});
    materials_.batches_flat += batches;
    if (extra.batch_mode.size() != batches) return;
    std::vector<u32> slots(batches);
    for (u32 b = 0; b < batches; ++b) slots[b] = static_cast<u32>(first + b);
    assign_materials(std::move(extra), slots);
}

// Rebinds batch `slots[i]` to `extra`'s batch i. A texture the level already holds is shared, not
// uploaded twice; a new one gets its resource and heap slot now and its texels with the next frame.
void Preview::assign_materials(MaterialScene extra, std::span<const u32> slots) {
    constexpr u32 kNone = MaterialScene::kNoTexture;
    const auto count_of = [this](ShadeMode mode) -> u32& {
        return mode == ShadeMode::Textured  ? materials_.batches_textured
               : mode == ShadeMode::Missing ? materials_.batches_missing
                                            : materials_.batches_flat;
    };
    const auto set_mode = [&](u32 batch, ShadeMode mode) {
        u32& was = count_of(materials_.batch_mode[batch]);
        if (was > 0) --was;
        materials_.batch_mode[batch] = mode;
        ++count_of(mode);
    };

    const std::size_t first_new = materials_.textures.size();
    std::vector<u32>  remap(extra.textures.size(), kNone);
    for (std::size_t t = 0; t < extra.textures.size(); ++t) {
        for (std::size_t held = 0; held < first_new; ++held) {
            if (materials_.textures[held].asset == extra.textures[t].asset) {
                remap[t] = static_cast<u32>(held);
                break;
            }
        }
        if (remap[t] != kNone) continue;
        remap[t] = static_cast<u32>(materials_.textures.size());
        materials_.textures.push_back(std::move(extra.textures[t]));
    }
    for (std::size_t i = 0; i < slots.size(); ++i) {
        const u32 texture = extra.batch_texture[i];
        u32       mapped = texture == kNone ? kNone : remap[texture];
        ShadeMode mode = extra.batch_mode[i];
        if (mapped != kNone && mapped < first_new && !textures_[mapped]) {
            mapped = kNone;   // shares a texture the level load already abandoned
            mode = ShadeMode::Missing;
        }
        materials_.batch_texture[slots[i]] = mapped;
        materials_.batch_source[slots[i]] = i < extra.batch_source.size() ? extra.batch_source[i] : BaseColourSource{};
        set_mode(slots[i], mode);

        const bool has_law = i < extra.batch_law.size() && i < extra.batch_emissive_texture.size()
                             && i < extra.batch_pass.size();
        u32 emissive = has_law && extra.batch_emissive_texture[i] != kNone ? remap[extra.batch_emissive_texture[i]]
                                                                          : kNone;
        if (emissive != kNone && emissive < first_new && !textures_[emissive]) emissive = kNone;
        materials_.batch_law[slots[i]] = has_law ? extra.batch_law[i] : codecs::MaterialLawParams{};
        materials_.batch_law[slots[i]].layer_row = slots[i];
        materials_.batch_layers[slots[i]] =
            has_law && i < extra.batch_layers.size() ? extra.batch_layers[i] : codecs::MaterialLayerLaws{};
        materials_.batch_emissive_texture[slots[i]] = emissive;
        materials_.batch_pass[slots[i]] = has_law ? extra.batch_pass[i] : BatchPass{};
        for (u32& map : materials_.batch_pass[slots[i]].maps) {
            if (map != kNone) map = remap[map];
            if (map != kNone && map < first_new && !textures_[map]) map = kNone;
        }
    }
    count_law_batches();
    if (materials_.textures.size() == first_new) return;

    textures_.resize(materials_.textures.size());
    if (!create_srv_heap(static_cast<UINT>(textures_.size())).ok()) {
        // No heap slot to point at: the rebound batches draw the missing flag and the textures are dropped.
        for (const u32 b : slots) {
            if (materials_.batch_texture[b] == kNone || materials_.batch_texture[b] < first_new) continue;
            materials_.batch_texture[b] = kNone;
            set_mode(b, ShadeMode::Missing);
        }
        for (const u32 b : slots) {
            if (materials_.batch_emissive_texture[b] != kNone && materials_.batch_emissive_texture[b] >= first_new) {
                materials_.batch_emissive_texture[b] = kNone;
            }
            for (u32& map : materials_.batch_pass[b].maps) {
                if (map != kNone && map >= first_new) map = kNone;
            }
        }
        count_law_batches();
        materials_.textures.resize(first_new);
        textures_.resize(first_new);
        return;
    }
    create_new_textures(first_new);
}

// Resources, views and pending uploads for materials_.textures from `first_new` on; textures_ already holds
// their slots and the heap has room for them.
void Preview::create_new_textures(std::size_t first_new) {
    for (std::size_t i = first_new; i < materials_.textures.size(); ++i) {
        const TextureUpload& upload = materials_.textures[i];
        pending_textures_.push_back(static_cast<u32>(i));
        const D3D12_RESOURCE_DESC desc = material_texture_desc(upload);
        if (!material_texture_shape_ok(upload)
            || FAILED(create_committed(device_.get(), D3D12_HEAP_TYPE_DEFAULT, desc, D3D12_RESOURCE_STATE_COPY_DEST,
                                       nullptr, textures_[i]))) {
            abandon_texture(i);
            continue;
        }
        write_texture_srv(static_cast<UINT>(i));
    }
}

// Runs between frames on the thread that drives the preview. Frames in flight still sample the old resources
// through the live heap, so they retire at this frame's fence and the views move to a fresh heap; the new
// resources take their texels through record_library_uploads, as an appended texture does.
std::size_t Preview::replace_textures(std::span<TextureUpload> uploads) {
    const std::vector<u32> slots = texture_swap_slots(materials_.textures, uploads);
    std::size_t            replaced = 0;
    for (std::size_t k = 0; k < uploads.size(); ++k) {
        const u32 i = slots[k];
        if (i == MaterialScene::kNoTexture || i >= textures_.size() || !textures_[i]) continue;
        if ((i < residency_plan_.streams.size() && residency_plan_.streams[i]) || (i < texture_inflight_.size() && texture_inflight_[i] != 0)) continue;
        TextureUpload& upload = uploads[k];
        Tracked        next;
        if (!material_texture_shape_ok(upload)
            || FAILED(create_committed(device_.get(), D3D12_HEAP_TYPE_DEFAULT, material_texture_desc(upload), D3D12_RESOURCE_STATE_COPY_DEST,
                                       nullptr, next))) {
            continue;
        }
        if (std::ranges::find(pending_textures_, i) == pending_textures_.end()) {
            // Its texels were copied, so texture_bytes_ counts them; the replacement's are counted when they are.
            const D3D12_RESOURCE_DESC old_desc = textures_[i].get()->GetDesc();
            UINT64                    old_bytes = 0;
            device_->GetCopyableFootprints(&old_desc, 0, UINT{old_desc.MipLevels} * old_desc.DepthOrArraySize, 0, nullptr, nullptr, nullptr,
                                           &old_bytes);
            texture_bytes_ -= std::min<u64>(texture_bytes_, old_bytes);
            pending_textures_.push_back(i);
        }
        if (i < texture_mips_.size()) {
            texture_texel_bytes_ -= std::min(texture_texel_bytes_, texel_bytes_for_mips(materials_.textures[i], texture_mips_[i]));
            texture_mips_[i] = upload.mip_count();
            texture_texel_bytes_ += texel_bytes_for_mips(upload, texture_mips_[i]);
        }
        retired_.emplace_back(std::move(textures_[i]), fence_next_);
        textures_[i] = std::move(next);
        materials_.textures[i] = std::move(upload);
        ++replaced;
    }
    if (replaced == 0) return 0;
    if (!create_srv_heap(static_cast<UINT>(textures_.size()), true).ok()) views_stale_ = true;
    stats_.texture_bytes = texture_bytes_;
    stats_.texture_texel_bytes = texture_texel_bytes_;
    return replaced;
}

namespace {

// Models whose shaderset rows differ between two reads of the level table, including models only
// one of them places.
std::unordered_set<u64> relinked_models(const StaticInstances& before, const StaticInstances& after) {
    using Rows = std::span<const std::pair<u64, u64>>;
    const auto rows_of = [](const StaticInstances& table, const StaticInstanceAsset& asset) {
        const Rows all(table.shadersets);
        return u64{asset.first} + asset.shader_count <= all.size() ? all.subspan(asset.first, asset.shader_count) : Rows{};
    };
    std::unordered_map<u64, Rows> old_rows;
    for (const StaticInstanceAsset& asset : before.assets) old_rows.emplace(asset.model, rows_of(before, asset));
    std::unordered_set<u64> changed;
    for (const StaticInstanceAsset& asset : after.assets) {
        const Rows rows = rows_of(after, asset);
        const auto old = old_rows.find(asset.model);
        if (old == old_rows.end() || !std::ranges::equal(old->second, rows)) changed.insert(asset.model);
        if (old != old_rows.end()) old_rows.erase(old);
    }
    for (const auto& [model, rows] : old_rows) changed.insert(model);
    return changed;
}

}  // namespace

// Re-resolves only the batches of models whose level-table rows moved -- what a material pick, its
// undo and its redo change -- instead of rebuilding and re-uploading the level's material scene.
void Preview::relink_changed_models(const StaticInstances& before) {
    MaterialSources& sources = asset_sources_.materials;
    const std::vector<MeshBatch>& batches = live_.mesh().batches;
    if (sources.materials == nullptr || sources.textures == nullptr || sources.link == nullptr) return;
    if (materials_.batch_mode.empty() || materials_.batch_mode.size() != batches.size()) return;
    if (!sources.link->open()) return;
    const std::unordered_set<u64> changed = relinked_models(before, sources.link->table());
    if (changed.empty()) return;

    MeshScene        subset;
    std::vector<u32> slots;
    for (u32 b = 0; b < batches.size(); ++b) {
        const MeshBatch& batch = batches[b];
        // A derived model on its root's run follows the root's rows, and leaves them when its own arrive.
        const bool relinked = changed.contains(batch.model_asset) || (batch.root_model != 0 && changed.contains(batch.root_model));
        if (batch.model_asset == 0 || !relinked) continue;
        slots.push_back(b);
        subset.batches.push_back(batches[b]);
    }
    if (slots.empty()) return;
    MaterialScene rebound = build_material_scene(subset, sources);
    if (rebound.batch_mode.size() != slots.size()) return;
    assign_materials(std::move(rebound), slots);
}

// Re-resolves, in place, the batches that draw a material or texture whose bytes an edit changed. A changed
// texture is never shared with its old upload: the batches get a fresh one and the old one retires.
void Preview::patch_materials(const ChangedAssets& changed) {
    MaterialSources& sources = asset_sources_.materials;
    const std::vector<MeshBatch>& batches = live_.mesh().batches;
    if (sources.materials == nullptr || sources.textures == nullptr) return;
    if (materials_.batch_mode.empty() || materials_.batch_mode.size() != batches.size()) return;

    constexpr u32     kNone = MaterialScene::kNoTexture;
    std::vector<bool> stale(materials_.textures.size(), false);
    std::vector<u32>  stale_textures;
    for (u32 t = 0; t < materials_.textures.size(); ++t) {
        if (!std::ranges::binary_search(changed.textures, materials_.textures[t].asset)) continue;
        stale[t] = true;
        stale_textures.push_back(t);
    }
    const auto is_stale = [&](u32 t) { return t != kNone && t < stale.size() && stale[t]; };
    MeshScene        subset;
    std::vector<u32> slots;
    for (u32 b = 0; b < batches.size(); ++b) {
        bool hit = std::ranges::binary_search(changed.materials, batches[b].material) || is_stale(materials_.batch_texture[b])
                   || is_stale(materials_.batch_emissive_texture[b]);
        for (const u32 map : materials_.batch_pass[b].maps) hit = hit || is_stale(map);
        if (!hit) continue;
        slots.push_back(b);
        subset.batches.push_back(batches[b]);
    }
    if (slots.empty()) return;
    if (sources.link != nullptr) sources.link->open();
    // The build and assign_materials share a held upload by asset; a stale one must not be found.
    for (const u32 t : stale_textures) materials_.textures[t].asset = 0;
    MaterialScene patched = build_material_scene(subset, sources, materials_.textures);
    if (patched.batch_mode.size() != slots.size()) return;
    assign_materials(std::move(patched), slots);
    for (const u32 t : stale_textures) {
        if (textures_[t]) abandon_texture(t);
    }
    ++batch_layers_version_;
    stats_.material_patches += slots.size();
}

// The copies extend_library left for the GPU: the appended vertices and indices, and the new
// textures' texels, recorded on the frame's own list ahead of its draws. Everything is allocated
// before anything is recorded or swapped, so a failure leaves the library as it was and the next
// frame retries it whole.
Status Preview::record_library_uploads(ID3D12GraphicsCommandList* list) {
    Status            status;
    const MeshScene&  mesh = live_.mesh();
    const std::size_t vertex_count = mesh.vertices.size();
    const std::size_t index_count = mesh.indices.size();
    if (vertex_count <= mesh_vertices_on_gpu_ && index_count <= mesh_indices_on_gpu_ && pending_textures_.empty()) {
        return status;
    }

    const UINT64 vertex_used = mesh_vertices_on_gpu_ * sizeof(MeshVertexPNT);
    const UINT64 vertex_bytes = vertex_count * sizeof(MeshVertexPNT) - vertex_used;
    const UINT64 index_used = mesh_indices_on_gpu_ * sizeof(u32);
    const UINT64 index_bytes = index_count * sizeof(u32) - index_used;

    struct TextureCopy {
        u32    index{};
        UINT64 offset{};
        UINT64 bytes{};
    };
    std::vector<TextureCopy> copies;
    std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> footprints;
    std::vector<UINT>                               row_counts;
    std::vector<UINT64>                             row_bytes;
    const auto subresources = [](const D3D12_RESOURCE_DESC& desc) { return UINT{desc.MipLevels} * desc.DepthOrArraySize; };
    UINT64 staging_bytes = vertex_bytes + index_bytes;
    for (u32 index : pending_textures_) {
        const D3D12_RESOURCE_DESC desc = textures_[index].get()->GetDesc();
        footprints.resize(std::max<std::size_t>(footprints.size(), subresources(desc)));
        row_counts.resize(footprints.size());
        row_bytes.resize(footprints.size());
        const TexturePlacement placed = place_texture(device_.get(), desc, subresources(desc), staging_bytes,
                                                      footprints.data(), row_counts.data(), row_bytes.data());
        copies.push_back({index, placed.base, placed.end - placed.base});
        staging_bytes = placed.end;
    }

    const auto allocate = [&](const Tracked& current, UINT64 capacity, UINT64 needed, Tracked& next,
                              UINT64& next_capacity) {
        if (needed == 0 || (current && needed <= capacity)) return true;
        next_capacity = needed + needed / 4;
        return SUCCEEDED(create_committed(device_.get(), D3D12_HEAP_TYPE_DEFAULT,
                                          buffer_desc(next_capacity, D3D12_RESOURCE_FLAG_NONE),
                                          D3D12_RESOURCE_STATE_COPY_DEST, nullptr, next));
    };
    Tracked     staging, next_vertices, next_indices;
    UINT64      next_vertex_capacity = 0, next_index_capacity = 0;
    u8*         mapped = nullptr;
    D3D12_RANGE no_read{0, 0};
    if (FAILED(create_committed(device_.get(), D3D12_HEAP_TYPE_UPLOAD,
                                buffer_desc(std::max(staging_bytes, UINT64{256}), D3D12_RESOURCE_FLAG_NONE),
                                D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, staging))
        || !allocate(mesh_vertices_, mesh_vertex_capacity_, vertex_used + vertex_bytes, next_vertices, next_vertex_capacity)
        || !allocate(mesh_indices_, mesh_index_capacity_, index_used + index_bytes, next_indices, next_index_capacity)
        || FAILED(staging.resource->Map(0, &no_read, reinterpret_cast<void**>(&mapped)))) {
        status.add(blocking("RND.MESH.EXTEND", "the GPU buffers for a newly placed asset could not be allocated."));
        return status;
    }

    std::memcpy(mapped, mesh.vertices.data() + mesh_vertices_on_gpu_, static_cast<std::size_t>(vertex_bytes));
    std::memcpy(mapped + vertex_bytes, mesh.indices.data() + mesh_indices_on_gpu_, static_cast<std::size_t>(index_bytes));
    // This frame reads a replaced buffer as its copy source, so it retires at this frame's fence.
    const auto append = [&](Tracked& buffer, UINT64& capacity, Tracked& next, UINT64 next_capacity, UINT64 used,
                            UINT64 bytes, UINT64 source, D3D12_RESOURCE_STATES ready) {
        if (next) {
            if (buffer && used > 0) {
                buffer.barrier(list, D3D12_RESOURCE_STATE_COPY_SOURCE);
                list->CopyBufferRegion(next.get(), 0, buffer.get(), 0, used);
            }
            if (buffer) retired_.emplace_back(std::move(buffer), fence_next_);
            buffer = std::move(next);
            capacity = next_capacity;
        }
        if (bytes > 0) {
            buffer.barrier(list, D3D12_RESOURCE_STATE_COPY_DEST);
            list->CopyBufferRegion(buffer.get(), used, staging.get(), source, bytes);
        }
        buffer.barrier(list, ready);
    };
    append(mesh_vertices_, mesh_vertex_capacity_, next_vertices, next_vertex_capacity, vertex_used, vertex_bytes, 0,
           D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
    append(mesh_indices_, mesh_index_capacity_, next_indices, next_index_capacity, index_used, index_bytes,
           vertex_bytes, D3D12_RESOURCE_STATE_INDEX_BUFFER);

    for (const TextureCopy& copy : copies) {
        Tracked&                  texture = textures_[copy.index];
        TextureUpload&            upload = materials_.textures[copy.index];
        const D3D12_RESOURCE_DESC desc = texture.get()->GetDesc();
        place_texture(device_.get(), desc, subresources(desc), copy.offset, footprints.data(), row_counts.data(),
                      row_bytes.data());
        copy_texture_levels(list, texture.get(), upload, footprints.data(), row_counts.data(), row_bytes.data(),
                            subresources(desc), mapped, staging.get());
        texture.barrier(list, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        texture_bytes_ += copy.bytes;
        upload.texels.clear();
        upload.texels.shrink_to_fit();
    }
    staging.resource->Unmap(0, nullptr);
    retired_.emplace_back(std::move(staging), fence_next_);

    mesh_vertices_on_gpu_ = vertex_count;
    mesh_indices_on_gpu_ = index_count;
    mesh_index_count_ = static_cast<UINT>(index_count);
    stats_.textures_appended += copies.size();
    stats_.textures_resident = static_cast<u32>(textures_.size());
    stats_.texture_bytes = texture_bytes_;
    pending_textures_.clear();
    return status;
}

void Preview::sync_live_counters() {
    stats_.structural_rebuilds = live_.counters.structural_rebuilds;
    stats_.transform_updates = live_.counters.transform_updates;
    stats_.library_extensions = live_.counters.library_extensions;
    stats_.assets_appended = live_.counters.assets_appended;
}

void Preview::release_retired(bool all) {
    const u64 completed = fence_->GetCompletedValue();
    gpusafe::progress().fence_completed = completed;
    // Freeing a texture takes up to a millisecond in the driver, and one frame can retire dozens. A new scene frees
    // them `all`: a renderer that draws only a frame or two per scene would never catch up.
    const auto done = std::partition(retired_.begin(), retired_.end(), [&](const std::pair<Tracked, u64>& entry) { return entry.second > completed; });
    const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(2);
    for (auto left = retired_.end() - done; left > 0; --left) {
        retired_.pop_back();
        if (!all && std::chrono::steady_clock::now() >= until) break;
    }
    std::erase_if(retired_heaps_, [&](const auto& entry) { return entry.second <= completed; });
    std::erase_if(retired_pageables_, [&](const auto& entry) { return entry.second <= completed; });
}

void Preview::refresh_extension_descriptors() {
    if (!srv_heap_) return;
    const UINT first = srv_capacity_ - kMaxPreviewExtensions * kExtensionDescriptors;
    for (std::size_t e = 0; e < extensions_.size(); ++e) {
        DescriptorAlloc& d = extensions_[e].descriptors;
        const UINT base = first + static_cast<UINT>(e) * kExtensionDescriptors;
        d.device = device_.get();
        d.cpu = srv_cpu_at(base);
        d.gpu = srv_gpu_at(base);
        d.increment = srv_stride_;
        d.count = kExtensionDescriptors;
        d.generation = srv_generation_;
    }
}

PreviewExtension* Preview::add_extension(std::unique_ptr<PreviewExtension> pass, bool game_ui) {
    if (!pass || extensions_.size() >= kMaxPreviewExtensions) return nullptr;
    extensions_.push_back({std::move(pass), game_ui, {}});
    refresh_extension_descriptors();
    return extensions_.back().pass.get();
}

// For release_all outside a frame: what it retires waits for the last submitted frame.
FrameCtx Preview::idle_frame_ctx() {
    FrameCtx ctx;
    ctx.frame_fence = fence_next_ - 1;
    ctx.game_view = game_view_;
    ctx.game_ui = game_ui_;
    ctx.retire = [this](Com<ID3D12Pageable> object) { retired_pageables_.emplace_back(std::move(object), fence_next_ - 1); };
    return ctx;
}

void Preview::set_game_ui(bool on) {
    on = on && !game_ui_forced_off_;
    if (on == game_ui_) return;
    game_ui_ = on;
    if (on) return;   // the canvas passes queue every canvas again on their next frame
    FrameCtx ctx = idle_frame_ctx();
    for (Extension& e : extensions_) {
        if (!e.game_ui) continue;
        ctx.descriptors = &e.descriptors;
        e.pass->release_all(ctx);
    }
}

// The descriptor an extension substitutes for a batch's base-colour or emissive texture (UI_GIZMOS U4's canvas receivers).
bool Preview::remap_batch_texture(std::size_t batch, u32 instance, u32 texture, D3D12_GPU_DESCRIPTOR_HANDLE& out) {
    if (extensions_.empty()) return false;
    const u64 symbol = texture != MaterialScene::kNoTexture && texture < materials_.textures.size() ? materials_.textures[texture].asset : 0;
    for (Extension& e : extensions_)
        if ((!e.game_ui || game_ui_) && e.pass->remap_texture(static_cast<u32>(batch), instance, symbol, out)) return true;
    return false;
}

// The game overrides a texture per receiver, on that model's own material instances, so a batch
// is drawn in runs of instances that agree on every substitution of its base-colour and emissive textures.
u32 Preview::batch_texture_run(std::size_t batch, u32 first, u32 count) {
    if (extensions_.empty() || count <= 1) return count;
    for (const u32 texture : materials_.canvas_slots(batch)) {
        if (texture == MaterialScene::kNoTexture || texture >= materials_.textures.size()) continue;
        const u64 symbol = materials_.textures[texture].asset;
        for (Extension& e : extensions_)
            if (!e.game_ui || game_ui_) count = std::clamp(e.pass->texture_run(static_cast<u32>(batch), first, count, symbol), 1u, count);
    }
    return count;
}

// Allocates the bigger buffer `count` needs without replacing the current one; upload_instances
// swaps it in when it records the copy. A frame refused after this call leaves every array usable.
Status Preview::reserve_instances(GpuArray& gpu, std::size_t count) {
    Status status;
    if (count <= gpu.capacity || count <= gpu.grown_capacity) return status;
    const UINT capacity = std::max(static_cast<UINT>(count), gpu.capacity * 2u);
    gpu.grown_capacity = 0;
    if (FAILED(create_committed(device_.get(), D3D12_HEAP_TYPE_DEFAULT,
                                buffer_desc(static_cast<UINT64>(capacity) * sizeof(GpuInstance), D3D12_RESOURCE_FLAG_NONE),
                                D3D12_RESOURCE_STATE_COPY_DEST, nullptr, gpu.grown))) {
        gpu.grown.resource.reset();
        status.add(blocking("RND.SCENE.ALLOC", "an instance buffer could not be allocated."));
        return status;
    }
    gpu.grown_capacity = capacity;
    return status;
}

void Preview::upload_instances(ID3D12GraphicsCommandList* list, FrameSlot& slot, UINT64& cursor, GpuArray& gpu,
                               std::span<const GpuInstance> data, bool all, std::span<const u32> slots) {
    gpu.count = static_cast<UINT>(data.size());
    if (data.empty()) return;
    if (data.size() > gpu.capacity) {
        // Frames still in flight read the old buffer; it is released once the newest of them is done.
        if (gpu.buffer) retired_.emplace_back(std::move(gpu.buffer), fence_next_ - 1);
        gpu.buffer = std::move(gpu.grown);
        gpu.capacity = gpu.grown_capacity;
        gpu.grown_capacity = 0;
        all = true;
    }
    if (!all && slots.empty()) return;

    gpu.buffer.barrier(list, D3D12_RESOURCE_STATE_COPY_DEST);
    const auto copy_run = [&](u32 first, u32 count) {
        const UINT64 bytes = static_cast<UINT64>(count) * sizeof(GpuInstance);
        std::memcpy(slot.upload_cpu + cursor, data.data() + first, static_cast<std::size_t>(bytes));
        list->CopyBufferRegion(gpu.buffer.get(), static_cast<UINT64>(first) * sizeof(GpuInstance),
                               slot.upload.get(), cursor, bytes);
        cursor += bytes;
        stats_.slots_uploaded += count;
        stats_.upload_bytes += bytes;
    };
    if (all) {
        copy_run(0, static_cast<u32>(data.size()));
    } else {
        upload_order_.assign(slots.begin(), slots.end());
        std::sort(upload_order_.begin(), upload_order_.end());
        std::size_t i = 0;
        while (i < upload_order_.size()) {
            std::size_t run_end = i + 1;
            while (run_end < upload_order_.size() && upload_order_[run_end] == upload_order_[run_end - 1] + 1) {
                ++run_end;
            }
            copy_run(upload_order_[i], static_cast<u32>(run_end - i));
            i = run_end;
        }
    }
    gpu.buffer.barrier(list, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
}

Status Preview::record_scene_uploads(ID3D12GraphicsCommandList* list, FrameSlot& slot,
                                     D3D12_GPU_VIRTUAL_ADDRESS& overlay_va, UINT& overlay_count) {
    Status status;
    release_retired();
    const LiveScene::Dirty&            dirty = live_.dirty();
    const std::span<const GpuInstance> markers = live_.markers();
    const std::span<const GpuInstance> meshes = live_.mesh().instances;
    if (dirty.overlay || overlay_stale_) {
        build_overlay(overlay_, live_.scene(), view_layers_, lightmaps_.probes.points, lightmaps_.volumes.candidates, grid_height_);
    }
    overlay_stale_ = false;
    const u32 face_target = face_overlay_.placement;
    if (face_target != ModelFaces::kNone) {
        const u32 slot_of_target = face_target < live_.scene().instances.size() ? live_.mesh_slot(face_target) : LiveScene::kNone;
        face_overlay_stale_ = face_overlay_stale_ || dirty.all_meshes
                              || std::find(dirty.meshes.begin(), dirty.meshes.end(), slot_of_target) != dirty.meshes.end();
    }
    if (face_overlay_stale_) {
        face_fill_.clear();
        face_lines_.clear();
        const std::shared_ptr<const ModelFaces> faces =
            face_target < live_.scene().instances.size() ? live_.model_faces(face_target) : nullptr;
        if (faces) {
            Affine world;
            std::memcpy(world.m, live_.scene().instances[face_target].world, sizeof world.m);
            build_face_overlay(*faces, world, face_overlay_, face_fill_, face_lines_);
        }
        face_overlay_stale_ = false;
    }

    rebind_moved_volumes(dirty, meshes);
    rebind_moved_probes(dirty);
    const bool   markers_all = dirty.all_markers || markers.size() > markers_gpu_.capacity;
    const bool   meshes_all = dirty.all_meshes || meshes.size() > meshes_gpu_.capacity;
    const UINT64 instance = sizeof(GpuInstance);
    const UINT64 needed = (markers_all ? markers.size() : dirty.markers.size()) * instance
                          + (meshes_all ? meshes.size() : dirty.meshes.size()) * instance
                          + overlay_.size() * sizeof(LineVertex) + lightmap_upload_bytes()
                          + (face_fill_.size() + face_lines_.size()) * sizeof(FaceOverlayVertex);
    if (needed > slot.upload_size) {
        const UINT64 size = std::max({needed, slot.upload_size * 2, UINT64{1} << 20});
        slot.upload_cpu = nullptr;
        slot.upload_size = 0;
        if (FAILED(create_committed(device_.get(), D3D12_HEAP_TYPE_UPLOAD,
                                    buffer_desc(size, D3D12_RESOURCE_FLAG_NONE),
                                    D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, slot.upload))) {
            status.add(blocking("RND.UPLOAD.ALLOC", "the per-frame upload buffer could not be allocated."));
            return status;
        }
        D3D12_RANGE no_read{0, 0};
        if (FAILED(slot.upload.resource->Map(0, &no_read, reinterpret_cast<void**>(&slot.upload_cpu)))) {
            status.add(blocking("RND.UPLOAD.MAP", "the per-frame upload buffer could not be mapped."));
            return status;
        }
        slot.upload_size = size;
    }

    status = reserve_instances(markers_gpu_, markers.size());
    if (status.ok()) status = reserve_instances(meshes_gpu_, meshes.size());
    if (!status.ok()) return status;

    UINT64 cursor = 0;
    upload_instances(list, slot, cursor, markers_gpu_, markers, markers_all, dirty.markers);
    upload_instances(list, slot, cursor, meshes_gpu_, meshes, meshes_all, dirty.meshes);
    cursor = (cursor + 255) & ~UINT64{255};
    status = record_lightmap_uploads(list, slot, cursor);
    if (!status.ok()) return status;

    overlay_count = static_cast<UINT>(overlay_.size());
    if (overlay_count > 0) {
        std::memcpy(slot.upload_cpu + cursor, overlay_.data(), overlay_.size() * sizeof(LineVertex));
        overlay_va = slot.upload.get()->GetGPUVirtualAddress() + cursor;
    }
    cursor += overlay_.size() * sizeof(LineVertex);
    const auto upload_face = [&](const std::vector<FaceOverlayVertex>& vertices) -> D3D12_GPU_VIRTUAL_ADDRESS {
        if (vertices.empty()) return 0;
        std::memcpy(slot.upload_cpu + cursor, vertices.data(), vertices.size() * sizeof(FaceOverlayVertex));
        const D3D12_GPU_VIRTUAL_ADDRESS va = slot.upload.get()->GetGPUVirtualAddress() + cursor;
        cursor += vertices.size() * sizeof(FaceOverlayVertex);
        return va;
    };
    face_fill_va_ = upload_face(face_fill_);
    face_lines_va_ = upload_face(face_lines_);
    live_.clear_dirty();
    return status;
}

Status Preview::ensure_targets(u32 width, u32 height) {
    Status status;
    width = std::max(width, 1u);
    height = std::max(height, 1u);
    if (target_width_ == width && target_height_ == height && hdr_target_) return status;

    // Only the last async capture used the capture set, and submit_capture saw its fence pass.
    if (!capture_targets_active_ || g_mutant_capture_drain) {
        status = wait_for_gpu();
        if (!status.ok()) return status;
        ++stats_.target_drains;
    }

    D3D12_CLEAR_VALUE colour_clear{};
    colour_clear.Format = kHdrFormat;
    std::memcpy(colour_clear.Color, options_.clear_colour.data(), sizeof colour_clear.Color);
    D3D12_CLEAR_VALUE depth_clear{};
    depth_clear.Format = kDepthFormat;
    depth_clear.DepthStencil.Depth = kDepthClear;

    if (FAILED(create_committed(device_.get(), D3D12_HEAP_TYPE_DEFAULT,
                                texture2d_desc(kHdrFormat, width, height, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET),
                                D3D12_RESOURCE_STATE_RENDER_TARGET, &colour_clear, hdr_target_))
        || FAILED(create_committed(device_.get(), D3D12_HEAP_TYPE_DEFAULT,
                                   texture2d_desc(kDepthStorageFormat, width, height, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL),
                                   D3D12_RESOURCE_STATE_DEPTH_WRITE, &depth_clear, depth_target_))
        || FAILED(create_committed(device_.get(), D3D12_HEAP_TYPE_DEFAULT,
                                   texture2d_desc(kSceneDepthFormat, width, height, D3D12_RESOURCE_FLAG_NONE),
                                   D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, nullptr, scene_depth_))
        || FAILED(create_committed(device_.get(), D3D12_HEAP_TYPE_DEFAULT,
                                   texture2d_desc(kSceneDepthFormat, width, height, D3D12_RESOURCE_FLAG_NONE),
                                   D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, nullptr, shaft_depth_))
        || FAILED(create_committed(device_.get(), D3D12_HEAP_TYPE_DEFAULT,
                                   texture2d_desc(kDisplayFormat, width, height, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET),
                                   D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, display_target_))
        || FAILED(create_committed(device_.get(), D3D12_HEAP_TYPE_DEFAULT,
                                   texture2d_desc(kBloomFormat, std::max(width / 2, 1u), std::max(height / 2, 1u), D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET),
                                   D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, bloom_half_))
        || FAILED(create_committed(device_.get(), D3D12_HEAP_TYPE_DEFAULT,
                                   texture2d_desc(kBloomFormat, std::max(width / 4, 1u), std::max(height / 4, 1u), D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET),
                                   D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, bloom_quarter_))
        || FAILED(create_committed(device_.get(), D3D12_HEAP_TYPE_DEFAULT,
                                   texture2d_desc(kBloomFormat, std::max(width / 4, 1u), std::max(height / 4, 1u), D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET),
                                   D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, bloom_scratch_))) {
        status.add(blocking("RND.TARGET.ALLOC", "the viewport render targets could not be allocated."));
        return status;
    }

    device_->CreateRenderTargetView(hdr_target_.get(), nullptr, rtv_at(0));
    D3D12_RENDER_TARGET_VIEW_DESC display_rtv{};
    display_rtv.Format = kDisplaySrgbFormat;
    display_rtv.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
    device_->CreateRenderTargetView(display_target_.get(), &display_rtv, rtv_at(1));
    device_->CreateRenderTargetView(bloom_half_.get(), nullptr, rtv_at(kRtvBloomHalf));
    device_->CreateRenderTargetView(bloom_quarter_.get(), nullptr, rtv_at(kRtvBloomQuarter));
    device_->CreateRenderTargetView(bloom_scratch_.get(), nullptr, rtv_at(kRtvBloomScratch));
    D3D12_DEPTH_STENCIL_VIEW_DESC depth_view{};
    depth_view.Format = kDepthFormat;
    depth_view.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
    device_->CreateDepthStencilView(depth_target_.get(), &depth_view, depth_dsv());
    write_hdr_srv();

    target_width_ = width;
    target_height_ = height;
    return status;
}

Status Preview::ensure_readback(u32 width, u32 height) {
    Status status;
    if (readback_width_ == width && readback_height_ == height && readback_) return status;
    const UINT64 row_pitch = (static_cast<UINT64>(width) * 4 + 255) & ~UINT64{255};
    if (FAILED(create_committed(device_.get(), D3D12_HEAP_TYPE_READBACK,
                                buffer_desc(row_pitch * height, D3D12_RESOURCE_FLAG_NONE),
                                D3D12_RESOURCE_STATE_COPY_DEST, nullptr, readback_))) {
        status.add(blocking("RND.CAPTURE.ALLOC", "the capture readback buffer could not be allocated."));
        return status;
    }
    readback_width_ = width;
    readback_height_ = height;
    return status;
}

Status Preview::ensure_source_readback(u32 width, u32 height) {
    Status status;
    if (source_readback_width_ == width && source_readback_height_ == height && source_readback_) {
        return status;
    }
    const UINT64 row_pitch = (static_cast<UINT64>(width) * kHdrBytesPerPixel + 255) & ~UINT64{255};
    if (FAILED(create_committed(device_.get(), D3D12_HEAP_TYPE_READBACK,
                                buffer_desc(row_pitch * height, D3D12_RESOURCE_FLAG_NONE),
                                D3D12_RESOURCE_STATE_COPY_DEST, nullptr, source_readback_))) {
        status.add(blocking("RND.CAPTURE.SRCALLOC",
                            "the tonemap-source readback buffer could not be allocated."));
        return status;
    }
    source_readback_width_ = width;
    source_readback_height_ = height;
    return status;
}

Status Preview::ensure_draw_id_targets(u32 width, u32 height) {
    Status status;
    if (draw_id_width_ == width && draw_id_height_ == height && draw_id_target_ && draw_id_readback_) return status;
    D3D12_CLEAR_VALUE clear{};
    clear.Format = kDrawIdFormat;
    const UINT64 row_pitch = draw_id_row_pitch(width);
    if (FAILED(create_committed(device_.get(), D3D12_HEAP_TYPE_DEFAULT,
                                texture2d_desc(kDrawIdFormat, width, height, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET),
                                D3D12_RESOURCE_STATE_RENDER_TARGET, &clear, draw_id_target_))
        || FAILED(create_committed(device_.get(), D3D12_HEAP_TYPE_READBACK, buffer_desc(row_pitch * height, D3D12_RESOURCE_FLAG_NONE),
                                   D3D12_RESOURCE_STATE_COPY_DEST, nullptr, draw_id_readback_))) {
        status.add(blocking("RND.CAPTURE.IDALLOC", "the draw-id target or its readback buffer could not be allocated."));
        return status;
    }
    device_->CreateRenderTargetView(draw_id_target_.get(), nullptr, rtv_at(kRtvDrawIds));
    draw_id_width_ = width;
    draw_id_height_ = height;
    return status;
}

void Preview::destroy_swapchain_targets() {
    for (Tracked& buffer : backbuffers_) buffer.resource.reset();
}

Status Preview::attach_window(NativeWindow window, u32 width, u32 height) {
    Status status;
    if (!device_ || !factory_) {
        status.add(blocking("RND.WINDOW.NODEVICE", "attach_window was called before the device came up."));
        return status;
    }
    window_ = static_cast<HWND>(window.handle);
    if (window_ == nullptr) {
        status.add(blocking("RND.WINDOW.NULL", "attach_window was given a null window handle."));
        return status;
    }
    window_width_ = std::max(width, 1u);
    window_height_ = std::max(height, 1u);

    DXGI_SWAP_CHAIN_DESC1 desc{};
    desc.Width = window_width_;
    desc.Height = window_height_;
    desc.Format = kDisplayFormat;
    desc.SampleDesc.Count = 1;
    desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    desc.BufferCount = kSwapchainBuffers;
    desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    desc.AlphaMode = DXGI_ALPHA_MODE_IGNORE;

    Com<IDXGISwapChain1> swapchain1;
    HRESULT hr = factory_->CreateSwapChainForHwnd(queue_.get(), window_, &desc, nullptr, nullptr,
                                                  swapchain1.put());
    if (FAILED(hr)) {
        status.add(hr_blocking("RND.WINDOW.SWAPCHAIN", "CreateSwapChainForHwnd", hr));
        return status;
    }
    hr = swapchain1->QueryInterface(IID_PPV_ARGS(swapchain_.put()));
    if (FAILED(hr)) {
        status.add(hr_blocking("RND.WINDOW.SWAPCHAIN3", "IDXGISwapChain3", hr));
        return status;
    }
    // Alt+Enter belongs to the editor, not to DXGI: a viewport that goes exclusive fullscreen
    // behind the user's back is a bug report, not a feature.
    factory_->MakeWindowAssociation(window_, DXGI_MWA_NO_ALT_ENTER);

    for (UINT i = 0; i < kSwapchainBuffers; ++i) {
        if (FAILED(swapchain_->GetBuffer(i, IID_PPV_ARGS(backbuffers_[i].resource.put())))) {
            status.add(blocking("RND.WINDOW.BUFFER", "a swapchain backbuffer could not be obtained."));
            return status;
        }
        backbuffers_[i].state = D3D12_RESOURCE_STATE_PRESENT;
    }
    return ensure_targets(window_width_, window_height_);
}

Status Preview::resize(u32 width, u32 height) {
    Status status;
    width = std::max(width, 1u);
    height = std::max(height, 1u);
    if (!swapchain_) return ensure_targets(width, height);
    if (width == window_width_ && height == window_height_) return status;

    status = wait_for_gpu();
    if (!status.ok()) return status;
    destroy_swapchain_targets();
    const HRESULT hr = swapchain_->ResizeBuffers(kSwapchainBuffers, width, height, kDisplayFormat, 0);
    if (FAILED(hr)) {
        status.add(hr_blocking("RND.WINDOW.RESIZE", "ResizeBuffers", hr));
        return status;
    }
    for (UINT i = 0; i < kSwapchainBuffers; ++i) {
        if (FAILED(swapchain_->GetBuffer(i, IID_PPV_ARGS(backbuffers_[i].resource.put())))) {
            status.add(blocking("RND.WINDOW.BUFFER", "a swapchain backbuffer could not be obtained "
                                                     "after a resize."));
            return status;
        }
        backbuffers_[i].state = D3D12_RESOURCE_STATE_PRESENT;
    }
    window_width_ = width;
    window_height_ = height;
    return ensure_targets(width, height);
}

Status Preview::render_frame(const FlyCamera& cam, u32 width, u32 height, Sink sink,
                             const RenderTargetView* external, bool selection_outline, const FaceView* face) {
    const auto cpu_started = std::chrono::steady_clock::now();
    Status     status;
    if (device_lost_) {
        status.add(blocking("RND.FRAME.LOST", "the preview is stopped after a device loss."));
        return status;
    }
    if (bindings_refused_) {
        status.add(blocking("RND.FRAME.REFUSED", "the preview is stopped: an earlier frame failed its binding checks."));
        return status;
    }
    status = advance_staged_uploads((sink == Sink::Readback || sink == Sink::ReadbackWithSource) && !submitting_async_);
    if (!status.ok()) return status;
    if (views_stale_) {
        status.add(blocking("RND.FRAME.HEAP", "the preview is stopped: its texture views could not be rebuilt after a "
                                              "texture changed size (the GPU is out of descriptor memory)."));
        return status;
    }

    status = ensure_targets(width, height);
    if (!status.ok()) return status;
    if (sink != Sink::Present) {
        status = ensure_readback(width, height);
        if (!status.ok()) return status;
    }
    if (sink == Sink::ReadbackWithSource) {
        status = ensure_source_readback(width, height);
        if (!status.ok()) return status;
    }
    // Only an interactive frame may draw the stand-in shading: a capture is a measurement.
    const auto pipelines_waited = std::chrono::steady_clock::now();
    if (sink != Sink::Present && sink != Sink::External) {
        const gpusafe::PhaseScope phase("pso-compile");
        const std::chrono::seconds limit = pipeline_wait_limit();
        if (pipelines_->wait_idle(shading_cancel_, limit) == dx::PipelineWait::timed_out) {
            Status refused;
            refused.add(blocking("RND.PSO.TIMEOUT",
                                 "The pipeline states did not finish compiling within " + std::to_string(limit.count())
                                     + " s, so the capture stopped before drawing. Nothing the GPU uses was freed; compiles "
                                       "already inside the driver finish on their own."));
            return refused;
        }
    }
    pipeline_wait_ms_ = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - pipelines_waited).count();
    frame_full_pipelines_ = pipelines_->idle();
    frame_stand_in_ = false;
    const bool draw_ids = draw_ids_wanted_ && sink == Sink::Readback && face == nullptr;
    if (draw_ids) {
        status = ensure_draw_id_targets(width, height);
        if (!status.ok()) return status;
    }

    if (face != nullptr && !lifetime_mutant_planted_ && lifetime_mutant() == LifetimeMutant::stale_descriptor) {
        lifetime_mutant_planted_ = true;
        status = wait_for_gpu();   // no list reads the descriptors rewritten below
        if (!status.ok()) return status;
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        desc.Width = 8;
        desc.Height = 8;
        desc.DepthOrArraySize = 1;
        desc.MipLevels = 1;
        desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        desc.SampleDesc.Count = 1;
        Com<ID3D12Resource> doomed;
        if (FAILED(device_->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE, nullptr,
                                                    IID_PPV_ARGS(doomed.put())))) {
            status.add(blocking("RND.MUTANT", "the stale-descriptor mutant could not create its texture."));
            return status;
        }
        D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
        srv.Format = desc.Format;
        srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srv.Texture2D.MipLevels = 1;
        device_->CreateShaderResourceView(doomed.get(), &srv, srv_cpu_at(kSrvDefaultTexture));
        for (UINT i = 0; i < textures_.size(); ++i) device_->CreateShaderResourceView(doomed.get(), &srv, srv_cpu_at(kSrvFirstTexture + i));
        doomed.reset();
        std::fprintf(stderr, "probesafe mutant stale_descriptor: the default and %zu material texture descriptors name a destroyed texture\n",
                     textures_.size());
    }

    double        waited_ms = 0.0;
    const auto wait_on = [&](u64 value, DWORD timeout_ms) {
        const u64 completed = fence_->GetCompletedValue();
        gpusafe::progress().fence_completed = completed;
        if (completed >= value) return true;
        const auto wait_started = std::chrono::steady_clock::now();
        const bool done = echo::gpusafe::wait_fence(fence_.get(), value, fence_event_, timeout_ms) == echo::gpusafe::FenceWait::Done;
        gpusafe::progress().fence_completed = fence_->GetCompletedValue();
        waited_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - wait_started).count();
        return done;
    };

    FrameSlot& slot = frames_[frame_index_];
    const bool slot_has_history = slot.fence_value != 0;
    if (slot_has_history && !wait_on(slot.fence_value, 2000)) {
        device_lost_ = true;
        status.add(blocking("RND.FRAME.TIMEOUT", "a queued frame did not finish within 2 s."));
        return status;
    }
    // Only after the slot has actually produced a frame: a READBACK heap is not documented to
    // arrive zeroed, and a "GPU time" read out of uninitialised memory is worse than no number.
    if (slot_has_history) read_previous_timestamps();
    const Status layers = write_batch_layers();
    for (const Diagnostic& d : layers.diagnostics()) status.add(d);

    const f32  aspect = static_cast<f32>(width) / static_cast<f32>(std::max(height, 1u));
    const Mat4 view_proj = face ? face->view_proj : cam.view_proj(aspect);
    const Vec3 eye = face ? face->eye : cam.eye;
    const bool probe_face = face && face->mode == CaptureMode::Probe;
    if (face || game_view_) selection_outline = false;
    const bool show_hidden = !face && !game_view_ && ball_batch_ == kNoBallBatch && (view_layers_ & kViewHiddenInGame) != 0;
    // A skinned batch draws its posed prefix; the unposed rest follow it in the same run (live_scene.cpp).
    const auto drawn_instances = [&](const MeshBatch& batch) {
        return show_hidden && batch.skinned ? std::max(batch.run_count, batch.instance_count) : batch.instance_count;
    };
    FrameConstants constants{};
    constants.ball_probe = kNoProbe;
    constants.ball_volume = kNoVolume;
    if (ball_batch_ != kNoBallBatch) {
        const i64 volume = ball_neutral_ ? -1 : select_volume(lightmaps_.volumes.candidates, ball_at_);
        constants.ball_volume = volume < 0 ? kNoVolume : static_cast<u32>(volume);
        constants.ball_lpidx = u32{live_.scene().probe_lit_light_mask} << 16;
    }
    constants.game_view = (game_view_ ? 1u : 0u) | (placeholder_probe_ ? 2u : 0u) | (program_emissive_ ? 0u : 4u);
    // Without probe and volume most programs draw black, so a neutral ball takes the work light instead.
    const ThumbnailLighting lighting = ball_batch_ != kNoBallBatch && ball_neutral_ ? ThumbnailLighting::WorkLight : thumbnail_lighting_;
    if (!face && lighting == ThumbnailLighting::Fullbright) constants.game_view |= 8u;
    const bool work_light = !face && lighting == ThumbnailLighting::WorkLight;
    if (!face && (lighting == ThumbnailLighting::TopSun || work_light)) constants.game_view |= 16u;
    if (work_light) constants.game_view |= 4096u;
    if (!face && !game_view_ && dim_unselected_) constants.game_view |= 32u;
    if (!game_view_ && dim_layers_) constants.game_view |= 64u;
    if (selection_map_light_ && !dim_unselected_) constants.game_view |= 16384u;   // face mode finds its target by the flag
    if (!face && vis_preview_ == VisPreviewMask::Ghost) constants.game_view |= 128u;
    if (!face && vis_preview_ == VisPreviewMask::Hide) constants.game_view |= 256u;
    const bool editor_frame = !face && !game_view_ && ball_batch_ == kNoBallBatch && thumbnail_lighting_ == ThumbnailLighting::Off;
    if (!face && ball_batch_ == kNoBallBatch && lighting == ThumbnailLighting::Off) constants.game_view |= 8192u;
    DebugViewPlan debug = editor_frame ? debug_view_plan(debug_view_) : DebugViewPlan{};
    if (debug.pipeline == DebugPipeline::Additive && !pso_debug_overdraw_) debug = {};
    ID3D12PipelineState* const debug_pso = debug.pipeline == DebugPipeline::Wireframe  ? pso_outline_.get()
                                           : debug.pipeline == DebugPipeline::Additive ? pso_debug_overdraw_.get()
                                                                                       : nullptr;
    constants.game_view |= debug.frame_bits;
    std::memcpy(constants.view_proj, view_proj.m, sizeof constants.view_proj);
    constants.camera_pos[0] = eye.x;
    constants.camera_pos[1] = eye.y;
    constants.camera_pos[2] = eye.z;
    constants.look_enabled = look_.apply ? 1.0f : 0.0f;
    constants.world_ambient[0] = lightmaps_.world_ambient.r;
    constants.world_ambient[1] = lightmaps_.world_ambient.g;
    constants.world_ambient[2] = lightmaps_.world_ambient.b;
    constants.lm_placement_count = static_cast<u32>(lightmaps_.placement_rows.size() / kLightmapPlacementWords);
    constants.lm_pool_vertices = static_cast<u32>(lightmaps_.uv_pool.size());
    constants.lm_slices_per_set = lightmaps_.slices_per_set;
    constants.gi_enabled = lightmap_gi_ && lightmaps_.active() && constants.lm_placement_count > 0 ? 1u : 0u;
    const VolumeScene& volumes = lightmaps_.volumes;
    // A rowless static takes the engine's black default set whether or not the volume term is on: it
    // is the static shader's own binding (volume_scene.hpp), not part of the dynamic volume lighting.
    // With GI off the shader leaves statics on the stand-in (scene.hlsl vs_main). Gated on the data,
    // not the buffer: the buffer is created by this frame's upload, before any draw.
    constants.volume_placement_count = static_cast<u32>(volumes.placement_volume.size());
    if ((volume_lighting_ || probe_face) && volumes.active() && volume_rows_
        && volume_textures_.size() == volumes.candidates.size() * kVolumeTexturesPerVolume + 1) {
        constants.volume_count = static_cast<u32>(volumes.candidates.size());
        constants.world_ambient_irradiance[0] = volumes.world_ambient_irradiance.r;
        constants.world_ambient_irradiance[1] = volumes.world_ambient_irradiance.g;
        constants.world_ambient_irradiance[2] = volumes.world_ambient_irradiance.b;
        constants.ggx_irradiance_intensity = volumes.ggx_irradiance_intensity;
    }
    constants.radiance_frame = constants.gi_enabled != 0 || constants.volume_count != 0 ? 1u : 0u;
    // A debug view's colours are display colours: no radiance encoding in the draws, no exposure or tone curve after.
    if (debug.frame_bits != 0) constants.radiance_frame = 0, constants.look_enabled = 0.0f;
    constants.material_array_base = material_array_base();
    const std::array<f32, 2> depth_ab = depth_linearisation(view_proj, eye);
    constants.depth_linear_ab[0] = depth_ab[0];
    constants.depth_linear_ab[1] = depth_ab[1];
    constants.shader_time = shader_time_;
    // A probe capture is scene-referred: the emissive programs' 1 / exp2(k_exposure) must not follow the display look.
    constants.exposure = probe_face ? lightmaps_.exposure : look_.exposure;
    constants.gi_page = lightmaps_.gi_page;
    constants.env_light_words = mesh_env_light_ ? static_cast<u32>(live_.mesh().env_lighting.size()) : 0u;
    const ProbeScene& probes = lightmaps_.probes;
    // The preview's shading toggles measure one term at a time; a probe face draws the game's full PS
    // (the lightmap's SH specular included), and whether it reflects the bound probe cubes is content.
    const bool ambient_specular = probe_face || ambient_specular_;
    const bool reflect_cubes = probe_face ? face->content.ambient_specular : ambient_specular_;
    if (ambient_specular && probes.active && probe_cubes_) {
        constants.probe_count = reflect_cubes ? probes.probe_count : 0u;
        constants.probe_placement_count = static_cast<u32>(probes.placement_probe.size());
        if (ball_batch_ != kNoBallBatch && !ball_neutral_ && !g_mutant_ball_no_probe_reflection)
            constants.ball_probe = codecs::select_probe(probes.points, ball_at_);
        constants.world_ambient_spec[0] = probes.world_ambient_spec.r;
        constants.world_ambient_spec[1] = probes.world_ambient_spec.g;
        constants.world_ambient_spec[2] = probes.world_ambient_spec.b;
        constants.sgopts[0] = probes.sg_rough_cutoff;
        constants.sgopts[1] = probes.cubemap_offset;
        constants.sg_sharpness = probes.sg_sharpness;
        constants.sg_ambient_spec = probes.sg_ambient_spec;
    }
    const UINT64 runtime_lights_slice = static_cast<UINT64>(frame_index_) * runtime_lights_capacity_ * sizeof(RuntimeLightGpu);
    const UINT64 batch_layers_slice = static_cast<UINT64>(frame_index_) * batch_layers_capacity_ * sizeof(codecs::MaterialLayerLaws);
    // Taken after upload_material_passes, which may grow the buffer and so move every slice.
    std::size_t param_bound = 0;   // a row packs its program's dwords or the stock transmittance's two
    for (const BatchPass& pass : materials_.batch_pass) param_bound += std::max<std::size_t>(pass.program_params.size(), 2);
    const bool   material_passes_ready = upload_material_passes(param_bound).ok();
    const UINT64 material_passes_slice = static_cast<UINT64>(frame_index_) * material_pass_slice_bytes();
    if (material_passes_ready && material_passes_cpu_ != nullptr) {
        const UINT64 params_offset = UINT64{material_passes_capacity_} * sizeof(MaterialPassGpu);
        pass_rows_cpu_.resize(materials_.batch_pass.size());
        pass_params_cpu_.clear();
        for (std::size_t b = 0; b < materials_.batch_pass.size(); ++b)
            pass_rows_cpu_[b] = material_pass_gpu(materials_.batch_pass[b], rim_lighting_ || probe_face, specular_map_ || probe_face, probe_face,
                                                  pass_params_cpu_, static_cast<u32>(params_offset));
        std::memcpy(material_passes_cpu_ + material_passes_slice, pass_rows_cpu_.data(), pass_rows_cpu_.size() * sizeof(MaterialPassGpu));
        std::memcpy(material_passes_cpu_ + material_passes_slice + params_offset, pass_params_cpu_.data(), pass_params_cpu_.size() * sizeof(f32));
    }
    if (runtime_lights_cpu_ != nullptr && !runtime_lights_.lights.empty() && (!probe_face || face->content.runtime_lights)) {
        std::memcpy(runtime_lights_cpu_ + runtime_lights_slice, runtime_lights_.lights.data(), runtime_lights_.lights.size() * sizeof(RuntimeLightGpu));
        constants.rt_primary_count = runtime_lights_.primary_count;
        constants.rt_light_count = runtime_lights_.level_first;
        constants.rt_level_slots = runtime_lights_.level_slots;
        constants.rt_primary_slot = runtime_lights_.primary_slot;
    }
    constants.fog_density = lightmaps_.fog_density;
    if (!probe_face) constants.fog = fog_rows_;
    constants.rt_occlusion_bound = (lightmap_dir_occ_ ? 1u : 0u) | (lightmap_pun_occ_ ? 2u : 0u)
                                   | (lightmap_ao0_ && lightmap_ao1_ ? 4u : 0u);
    // The primary light's cascades, fitted to whichever view this frame renders (the camera or a probe face).
    CascadeFit cascades;
    if (constants.rt_primary_count != 0 && runtime_lights_.cascade_shadowed) {
        cascades = fit_cascades(view_proj, eye, runtime_lights_.primary_direction, runtime_lights_.primary_filter_size);
        if (cascades.count != 0) {
            const Status targets = ensure_cascade_targets();
            if (!targets.ok()) return targets;
        }
    }
    constants.csm_count = cascades.count;
    constants.eye_forward[0] = cascades.eye_forward.x;
    constants.eye_forward[1] = cascades.eye_forward.y;
    constants.eye_forward[2] = cascades.eye_forward.z;
    write_decal_frame(DecalView{view_proj, eye, cascades.eye_forward, width, height}, constants);
    std::memcpy(constants.csm_rows, cascades.uvz_rows, sizeof constants.csm_rows);
    std::memcpy(constants.csm_splits, cascades.splits, sizeof constants.csm_splits);
    std::memcpy(constants.csm_offsets, cascades.offsets, sizeof constants.csm_offsets);
    std::memcpy(constants.csm_scales, cascades.scales, sizeof constants.csm_scales);
    constants.exposure_ev = look_.exposure_ev;
    constants.hable_a = look_.curve.A;
    constants.hable_b = look_.curve.B;
    constants.hable_c = look_.curve.C;
    constants.hable_d = look_.curve.D;
    constants.hable_denominator = look_.hable_denominator;
    constants.saturation = look_.saturation;
    for (u32 i = 0; i < 3; ++i) constants.saturation_levels[i] = look_.saturation_levels[i];
    constants.offset_center = look_.offset_center;
    constants.screen_tint[0] = look_.screen_tint.r;
    constants.screen_tint[1] = look_.screen_tint.g;
    constants.screen_tint[2] = look_.screen_tint.b;
    constants.preserve_luminance = look_.preserve_luminance ? 1.0f : 0.0f;
    constants.offset_low[0] = look_.offset_low.r;
    constants.offset_low[1] = look_.offset_low.g;
    constants.offset_low[2] = look_.offset_low.b;
    constants.offset_mid[0] = look_.offset_mid.r;
    constants.offset_mid[1] = look_.offset_mid.g;
    constants.offset_mid[2] = look_.offset_mid.b;
    constants.offset_high[0] = look_.offset_high.r;
    constants.offset_high[1] = look_.offset_high.g;
    constants.offset_high[2] = look_.offset_high.b;
    if (work_light) use_work_light(constants);
    // ECHO_D3D12_ZERO=<gi,vol,probe,rt,csm,rad> under WARP: turns shading terms off to bisect a faulting
    // pixel shader. Diagnosis only.
    static const std::string zero_terms = [] {
        char*       env = nullptr;
        std::size_t size = 0;
        if (!d3d12_use_warp() || _dupenv_s(&env, &size, "ECHO_D3D12_ZERO") != 0 || env == nullptr) return std::string{};
        std::string terms = env;
        std::free(env);
        return terms;
    }();
    if (!zero_terms.empty()) {
        const auto zero = [&](const char* term) { return zero_terms.find(term) != std::string::npos; };
        if (zero("gi")) constants.gi_enabled = 0;
        if (zero("vol")) constants.volume_count = constants.volume_placement_count = 0;
        if (zero("probe")) constants.probe_count = constants.probe_placement_count = 0;
        if (zero("rt")) constants.rt_primary_count = constants.rt_light_count = constants.rt_level_slots = 0;
        if (zero("csm")) constants.csm_count = 0;
        if (zero("rad")) constants.radiance_frame = 0;
    }
    std::memcpy(constant_cpu_ + frame_constants_offset(frame_index_, 0), &constants, sizeof constants);
    // The casters' blocks: each cascade's projection, and nothing a depth pass could spend time shading.
    for (u32 c = 0; c < cascades.count; ++c) {
        FrameConstants caster = constants;
        std::memcpy(caster.view_proj, cascades.caster_view_proj[c].m, sizeof caster.view_proj);
        caster.gi_enabled = 0;
        caster.radiance_frame = 0;
        caster.volume_count = 0;
        caster.volume_placement_count = 0;
        caster.probe_count = 0;
        caster.rt_primary_count = 0;
        caster.rt_light_count = 0;
        caster.rt_level_slots = 0;
        caster.csm_count = 0;
        std::memcpy(constant_cpu_ + frame_constants_offset(frame_index_, 1 + c), &caster, sizeof caster);
    }

    slot.allocator->Reset();
    list_->Reset(slot.allocator.get(), nullptr);
    ID3D12GraphicsCommandList* list = list_.get();

    for (StageInfo& stage : stages_) {
        stage.draws = 0;
        stage.instances = 0;
    }
    stamp(list, kFrameTotalBegin);
    // Read-backs and captures show the settled residency for their camera; the viewport streams.
    const bool presented = face == nullptr && sink != Sink::Readback && sink != Sink::ReadbackWithSource;
    const bool settling = capture_residency_ == CaptureResidency::Settle;
    // Textures extend_library just created (a layer load) get their first texels before residency is decided, so
    // this frame raises them with the rest instead of drawing them at their initial mips until the next one.
    if (const Status library = record_library_uploads(list); !library.ok()) {
        list->Close();
        return library;
    }
    const bool held = presented && textures_held_ && texture_mips_.size() == materials_.textures.size();
    if (capture_residency_ != CaptureResidency::Frozen && !held) {
        const Status streamed = stream_textures(list, ResidencyView{eye, face ? nullptr : &view_proj},
                                                settling || !presented || stream_settle_mutant() != StreamSettle::off,
                                                settling || (presented && stream_settle_mutant() == StreamSettle::full_chain));
        if (!streamed.ok()) {
            list->Close();
            return streamed;
        }
    } else if (face != nullptr && !capture_plant_done_ && capture_plant() == CapturePlant::heap_rebuild) {
        capture_plant_done_ = true;
        (void)create_srv_heap(static_cast<UINT>(textures_.size()), true);
    }

    // Set once for the frame. Every pass that binds a descriptor table -- the forward pass for a
    // batch's base colour, the resolve pass for the HDR source -- reads from this one heap, so
    // there is never a heap change mid-frame to stall on.
    ID3D12DescriptorHeap* frame_heaps[] = {srv_heap_.get()};
    list->SetDescriptorHeaps(1, frame_heaps);

    D3D12_GPU_VIRTUAL_ADDRESS overlay_va = 0;
    UINT                      overlay_count = 0;
    const Status uploaded = record_scene_uploads(list, slot, overlay_va, overlay_count);
    if (!uploaded.ok()) {
        list->Close();
        return uploaded;
    }

    const D3D12_VIEWPORT viewport{0.f, 0.f, static_cast<FLOAT>(width), static_cast<FLOAT>(height), 0.f, 1.f};
    const D3D12_RECT     scissor{0, 0, static_cast<LONG>(width), static_cast<LONG>(height)};
    const D3D12_CPU_DESCRIPTOR_HANDLE dsv = depth_dsv();
    const D3D12_CPU_DESCRIPTOR_HANDLE hdr_rtv = rtv_at(0);
    const D3D12_CPU_DESCRIPTOR_HANDLE display_rtv = rtv_at(1);

    // UI_GIZMOS R0: the extensions' call sites. After each hook the frame's own heap and viewport are put back.
    // With the Game UI switch off no Game UI extension is called at all.
    FrameCtx hook_ctx;
    hook_ctx.cl = list;
    hook_ctx.frame_fence = fence_next_;
    hook_ctx.fence = fence_.get();
    hook_ctx.game_view = game_view_;
    hook_ctx.capture = sink != Sink::Present && sink != Sink::External;
    hook_ctx.probe_face = probe_face;
    hook_ctx.exclusive_jobs = face != nullptr || capture_residency_ != CaptureResidency::Streaming;
    hook_ctx.game_ui = game_ui_;
    hook_ctx.scene_depth_srv = srv_gpu_at(kSrvSceneDepth);
    if (face == nullptr) {
        hook_ctx.view = cam.view();
        hook_ctx.proj = cam.proj(aspect);
    }
    hook_ctx.view_proj = view_proj;
    hook_ctx.width = width;
    hook_ctx.height = height;
    hook_ctx.retire = [this](Com<ID3D12Pageable> object) { retired_pageables_.emplace_back(std::move(object), fence_next_); };
    const auto run_hooks = [&](void (PreviewExtension::*hook)(FrameCtx&)) {
        if (extensions_.empty()) return;
        for (Extension& e : extensions_) {
            if (e.game_ui && !game_ui_) continue;
            hook_ctx.descriptors = &e.descriptors;
            (e.pass.get()->*hook)(hook_ctx);
        }
        list->SetDescriptorHeaps(1, frame_heaps);
        list->RSSetViewports(1, &viewport);
        list->RSSetScissorRects(1, &scissor);
    };
    run_hooks(&PreviewExtension::upload);
    run_hooks(&PreviewExtension::pre_scene);
    // The marker count, not the scene's: LiveScene keeps only the placements no mesh covers in
    // markers(), and drawing the scene's count would read past the buffer and draw a marker on
    // top of every placement that has geometry.
    const bool cubes = (view_layers_ & (kViewMarkers | kViewMarkerCubes)) == (kViewMarkers | kViewMarkerCubes);
    // An actor whose canvas shows on its own mesh is seen (and picked) there; its cube would cover the canvas.
    const UINT hidden_receiver_markers =
        canvas_receivers_drawn() && !receiver_markers_drawn_ ? std::min(live_.canvas_receiver_markers(), markers_gpu_.count) : 0u;
    const UINT instance_count = probe_face || game_view_ || !cubes || ball_batch_ != kNoBallBatch ? 0u : markers_gpu_.count - hidden_receiver_markers;

    const D3D12_VERTEX_BUFFER_VIEW cube_vbv{
        cube_vertices_.get()->GetGPUVirtualAddress(),
        static_cast<UINT>(cube_vertex_count_ * sizeof(MeshVertex)),
        static_cast<UINT>(sizeof(MeshVertex))};
    const D3D12_INDEX_BUFFER_VIEW cube_ibv{cube_indices_.get()->GetGPUVirtualAddress(),
                                           static_cast<UINT>(cube_index_count_ * sizeof(u16)),
                                           DXGI_FORMAT_R16_UINT};

    const auto bind_scene = [&] {
        list->RSSetViewports(1, &viewport);
        list->RSSetScissorRects(1, &scissor);
        list->SetGraphicsRootSignature(scene_root_.get());
        list->SetGraphicsRootConstantBufferView(0, constant_buffer_.get()->GetGPUVirtualAddress() + frame_constants_offset(frame_index_, 0));
        if (instance_count > 0) {
            list->SetGraphicsRootShaderResourceView(1, markers_gpu_.buffer.get()->GetGPUVirtualAddress());
        }
        // The markers and the overlay never sample, but the root signature is shared, so the two
        // material slots are given defined values rather than whatever the last pass left in them.
        list->SetGraphicsRootDescriptorTable(2, srv_gpu_at(kSrvDefaultTexture));
        list->SetGraphicsRootDescriptorTable(8, srv_gpu_at(kSrvDefaultTexture));
        list->SetGraphicsRootDescriptorTable(17, srv_gpu_at(kSrvFirstTexture));
        list->SetGraphicsRoot32BitConstant(3, static_cast<UINT>(ShadeMode::Flat), 0);
        list->SetGraphicsRoot32BitConstant(3, MeshBatch::kNoMeshRow, 1);
        const codecs::MaterialLawParams no_law{};
        list->SetGraphicsRoot32BitConstant(3, 0u, 2);
        list->SetGraphicsRoot32BitConstants(3, sizeof no_law / 4, &no_law, 4);
        // The markers have no material pass; left unset, pass_index sends them down the backdrop or FX PS.
        const BlendConstants no_pass{{1.f, 1.f, 1.f}, 0.f, 1.f, -1.f, 0.f, kNoPassMap};
        list->SetGraphicsRoot32BitConstants(3, sizeof no_pass / 4, &no_pass, kBatchBlendOffset);
        // gi_enabled == 0 keeps the shader off these when there is no lightmap; the constant
        // buffer stands in so every root parameter is still a valid address.
        const D3D12_GPU_VIRTUAL_ADDRESS fallback = constant_buffer_.get()->GetGPUVirtualAddress();
        list->SetGraphicsRootShaderResourceView(18, material_passes_buffer_ ? material_passes_buffer_.get()->GetGPUVirtualAddress() + material_passes_slice : fallback);
        list->SetGraphicsRootShaderResourceView(20, mesh_env_light_ ? mesh_env_light_.get()->GetGPUVirtualAddress() : fallback);
        for (u32 b = 0; b < 3; ++b) {
            const Tracked& buffer = lightmap_buffers_[b];
            list->SetGraphicsRootShaderResourceView(4 + b, buffer ? buffer.get()->GetGPUVirtualAddress() : fallback);
        }
        list->SetGraphicsRootDescriptorTable(7, srv_gpu_at(kSrvLightmapGi));
        const Tracked& volume_index = lightmap_buffers_[kVolumeBuffer];
        list->SetGraphicsRootShaderResourceView(9, volume_index ? volume_index.get()->GetGPUVirtualAddress() : fallback);
        list->SetGraphicsRootDescriptorTable(10, srv_gpu_at(kSrvVolumeFirst));
        list->SetGraphicsRootShaderResourceView(11, volume_rows_ ? volume_rows_.get()->GetGPUVirtualAddress() : fallback);
        list->SetGraphicsRootShaderResourceView(12, runtime_lights_buffer_ ? runtime_lights_buffer_.get()->GetGPUVirtualAddress() + runtime_lights_slice : fallback);
        list->SetGraphicsRootDescriptorTable(13, srv_gpu_at(kSrvCascadeMoments));
        list->SetGraphicsRootDescriptorTable(14, srv_gpu_at(kSrvProbeCubes));
        list->SetGraphicsRootDescriptorTable(22, srv_gpu_at(kSrvSceneDepth));
        for (const u32 b : {kProbeBoxBuffer, kProbeBuffer}) {
            const Tracked& buffer = lightmap_buffers_[b];
            list->SetGraphicsRootShaderResourceView(b == kProbeBoxBuffer ? 15 : 16,
                                                    buffer ? buffer.get()->GetGPUVirtualAddress() : fallback);
        }
        list->SetGraphicsRootShaderResourceView(19, batch_layers_buffer_ ? batch_layers_buffer_.get()->GetGPUVirtualAddress() + batch_layers_slice : fallback);
        list->SetGraphicsRootShaderResourceView(21, decal_buffer_ ? decal_buffer_.get()->GetGPUVirtualAddress() + frame_index_ * decal_slice_bytes_ : fallback);
    };

    // Real geometry, drawn with the SAME vertex shader, input layout and pipeline states as the
    // markers -- a mesh vertex is the same position+normal record the marker cube uses, so nothing
    // new enters the frame graph. One rebind and one instanced draw per submesh.
    const D3D12_VERTEX_BUFFER_VIEW mesh_vbv{
        mesh_vertices_ ? mesh_vertices_.get()->GetGPUVirtualAddress() : 0,
        static_cast<UINT>(live_.mesh().vertices.size() * sizeof(MeshVertexPNT)),
        static_cast<UINT>(sizeof(MeshVertexPNT))};
    const D3D12_INDEX_BUFFER_VIEW mesh_ibv{
        mesh_indices_ ? mesh_indices_.get()->GetGPUVirtualAddress() : 0,
        static_cast<UINT>(mesh_index_count_ * sizeof(u32)), DXGI_FORMAT_R32_UINT};
    const bool has_meshes = mesh_vertices_ && mesh_indices_ && !live_.mesh().batches.empty()
                            && meshes_gpu_.buffer && meshes_gpu_.count > 0;
    const bool has_materials = materials_.batch_mode.size() == live_.mesh().batches.size();
    u32        texture_binds = 0;
    u32        canvas_rows_dropped = 0;
    u32        drew_textured = 0;
    u32        drew_flat = 0;
    u32        drew_missing = 0;
    bool       replaying_ids = false;   // the draw-id pass reuses the draw loops but counts nothing
    bool       depth_prepass = false;
    colour_shaders_.assign(has_meshes ? live_.mesh().batches.size() : 0, ColourShader::NotDrawn);
    const auto note_colour_shader = [&](std::size_t batch, const ForwardPso& family, ID3D12PipelineState* pso) {
        const bool missing = has_materials && materials_.batch_mode[batch] == ShadeMode::Missing;   // the checker
        colour_shaders_[batch] = pso == family.generic.get() || missing ? ColourShader::Generic : ColourShader::Program;
    };

    // `shade` is false in the depth prepass: it writes no colour, samples nothing, and binding a
    // texture per batch there would be pure state-change cost against an empty pixel shader.
    const bool has_laws = (material_law_ || probe_face) && has_materials && materials_.batch_law.size() == live_.mesh().batches.size();
    const bool has_passes = (blending_ || probe_face) && has_materials && materials_.batch_pass.size() == live_.mesh().batches.size();
    static const BatchPass kForwardOpaque{};
    const auto pass_of = [&](std::size_t i) -> const BatchPass& {
        return has_passes ? materials_.batch_pass[i] : kForwardOpaque;
    };
    // Under a thumbnail light no shader program runs (scene.hlsl thumbnail_shade), so nothing waits for one to compile.
    const bool programs_run = face || lighting == ThumbnailLighting::Off;
    const auto chunk_of = [&](const BatchPass& pass) {
        return !programs_run || probe_occluder(pass, probe_face) ? kNoChunk : program_chunk(pass);
    };
    // A dynamic mesh carries no mesh row (mesh_scene.hpp); the backdrop's draws are its own class.
    const auto content_skips = [&](std::size_t i) {
        if (ball_batch_ != kNoBallBatch && !g_mutant_ball_draws_scene) return true;   // a ball capture draws the sphere alone
        const MeshBatch& batch = live_.mesh().batches[i];
        if (batch.environment) {
            return (probe_face ? !face->content.backdrop : !backdrop_)
                   || std::ranges::binary_search(hidden_backdrop_, model::BackdropPiece{batch.backdrop_row, batch.row_triangle_base * 3});
        }
        if (batch.canvas_receiver) {
            if ((!probe_face || face->content.canvas_receivers) && canvas_receivers_drawn()) return false;
            // Main never drew a scripted receiver; an unscripted one falls to main's unscripted switch.
            if (!batch.unscripted_instance_model) return true;
        }
        if (batch.instance_model) return probe_face ? !face->content.instance_models : !instance_models_;
        if (batch.unscripted_instance_model) {
            return probe_face ? !face->content.unscripted_instance_models : !(unscripted_instance_models_ || show_hidden);
        }
        if (!probe_face) return false;
        if (!face->content.dynamics && batch.mesh_row == MeshBatch::kNoMeshRow) return true;
        return !face->content.translucent && draws_blended(pass_of(i));
    };
    const bool emissive_off = probe_face && !face->content.emissive;
    struct Bound {
        u32 texture = MaterialScene::kNoTexture;
        u32 mode = 0xFFFFFFFFu;
        u32 row = MeshBatch::kNoMeshRow;
        u32 emissive = MaterialScene::kNoTexture;
        u32 bits = 0xFFFFFFFFu;
        const codecs::MaterialLawParams* law = nullptr;
        const BatchPass* pass = nullptr;
        u32 pass_row = kNoPassMap;
    };
    const auto begin_batches = [&](bool shade) {
        list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        list->IASetVertexBuffers(0, 1, &mesh_vbv);
        list->IASetIndexBuffer(&mesh_ibv);
        if (shade && !has_laws) {
            const codecs::MaterialLawParams no_law{};
            list->SetGraphicsRoot32BitConstants(3, sizeof no_law / 4, &no_law, kBatchLawOffset);
        }
    };
    // The pass row a batch's instance draws with. The game swaps a receiver's texture wherever its material holds
    // it, so a canvas replaces every pass map naming its texture: in a copy of the batch's row, appended past the
    // batches' rows, with the RT's material_maps index (the extensions' descriptors sit in the same heap).
    MaterialPassGpu* const pass_rows =
        material_passes_ready && material_passes_cpu_ != nullptr ? reinterpret_cast<MaterialPassGpu*>(material_passes_cpu_ + material_passes_slice) : nullptr;
    const std::size_t batch_rows = materials_.batch_pass.size();
    std::size_t       canvas_rows = 0;
    canvas_pass_rows_cpu_.clear();
    const auto pass_row_of = [&](std::size_t i, u32 instance) -> u32 {
        const u32 own = static_cast<u32>(i);
        if (pass_rows == nullptr || canvas_pass_maps_off_ || extensions_.empty() || i >= batch_rows) return own;
        MaterialPassGpu row = pass_rows_cpu_[i];
        std::array<std::pair<u32, u32>, 4> swapped{};   // (texture, RT index); a material rarely names more than one canvas texture
        std::size_t                        swaps = 0;
        bool                               changed = false;
        const UINT64                       first_texture = srv_gpu_at(kSrvFirstTexture).ptr;
        for (u32& map : row.maps) {
            if (map == kNoPassMap || map >= materials_.textures.size()) continue;
            const auto hit = std::find_if(swapped.begin(), swapped.begin() + swaps, [&](const auto& s) { return s.first == map; });
            if (hit != swapped.begin() + swaps) {
                if (hit->second != kNoPassMap) map = hit->second, changed = true;
                continue;
            }
            D3D12_GPU_DESCRIPTOR_HANDLE rt{};
            const u32 index = remap_batch_texture(i, instance, map, rt) && rt.ptr >= first_texture
                                  ? static_cast<u32>((rt.ptr - first_texture) / srv_stride_) : kNoPassMap;
            if (swaps < swapped.size()) swapped[swaps++] = {map, index};
            if (index != kNoPassMap) map = index, changed = true;
        }
        if (!changed) return own;
        for (std::size_t r = 0; r < canvas_rows; ++r)
            if (std::memcmp(&canvas_pass_rows_cpu_[r], &row, sizeof row) == 0) return static_cast<u32>(batch_rows + r);
        if (canvas_rows == kCanvasPassRows) {
            ++canvas_rows_dropped;
            return own;
        }
        canvas_pass_rows_cpu_.push_back(row);
        pass_rows[batch_rows + canvas_rows] = row;
        return static_cast<u32>(batch_rows + canvas_rows++);
    };
    // Everything a batch's draw reads except its instance run.
    const auto bind_batch = [&](Bound& bound, std::size_t i, bool shade, u32 instance = 0) {
        const MeshBatch& batch = live_.mesh().batches[i];
        if (shade) {
            const BatchPass& pass = pass_of(i);
            u32 bits = 0;
            if (draws_blended(pass)) bits |= kBatchTranslucent;
            if (bucket_of(pass) == Bucket::AlphaTested) bits |= kBatchAlphaTest;
            if (pass.blend.fresnel) bits |= kBatchFresnel;
            if (has_materials && materials_.batch_pass.size() == live_.mesh().batches.size() && !pass.has_material)
                bits |= kBatchNoMaterial;
            if (has_laws) {
                const codecs::MaterialLawParams& law = materials_.batch_law[i];
                if (emissive_off) {
                    codecs::MaterialLawParams dark = law;
                    dark.emissive_intensity = 0.f;
                    dark.emissive_scale = 0.f;   // and a layered batch's layers 1-3
                    list->SetGraphicsRoot32BitConstants(3, sizeof dark / 4, &dark, kBatchLawOffset);
                    bound.law = nullptr;
                } else if (bound.law == nullptr || std::memcmp(bound.law, &law, sizeof law) != 0) {
                    list->SetGraphicsRoot32BitConstants(3, sizeof law / 4, &law, kBatchLawOffset);
                    bound.law = &law;
                }
                const u32 emissive = materials_.batch_emissive_texture[i];
                D3D12_GPU_DESCRIPTOR_HANDLE emissive_remapped{};
                if (emissive != MaterialScene::kNoTexture && remap_batch_texture(i, instance, emissive, emissive_remapped)) {
                    list->SetGraphicsRootDescriptorTable(8, emissive_remapped);
                    bound.emissive = kRemappedTexture;
                    ++texture_binds;
                    if (!(depth_prepass && prepass_canvas_clip_off_)) bits |= kBatchCanvasEmissive;
                } else if (emissive != bound.emissive) {
                    list->SetGraphicsRootDescriptorTable(
                        8, srv_gpu_at(emissive == MaterialScene::kNoTexture ? kSrvDefaultTexture
                                                                            : kSrvFirstTexture + emissive));
                    bound.emissive = emissive;
                    ++texture_binds;
                }
                if (emissive != MaterialScene::kNoTexture) bits |= kBatchEmissiveBound;
            }
            if (batch.env_light != MeshBatch::kNoEnvLight) bits |= kBatchEnvLit;
            const std::vector<GpuInstance>& placed = live_.mesh().instances;
            const std::vector<SceneClass>&  classes = live_.scene().classes;
            if (batch.first_instance < placed.size() && placed[batch.first_instance].klass < classes.size()
                && classes[placed[batch.first_instance].klass].kind == ClassKind::DynamicMeshAsset)
                bits |= kBatchDynamic;
            if (bits != bound.bits) {
                list->SetGraphicsRoot32BitConstant(3, bits, 2);
                bound.bits = bits;
            }
            const u32 pass_row = has_passes && material_passes_cpu_ != nullptr ? pass_row_of(i, instance) : kNoPassMap;
            if (&pass != bound.pass || pass_row != bound.pass_row) {
                const codecs::MaterialBlendParams&    b = pass.blend;
                const codecs::MaterialSpecularParams& sp = pass.specular;
                const BlendConstants blend{{b.transmittance.x, b.transmittance.y, b.transmittance.z},
                                           b.fresnel_factor, b.opacity_scale, sp.has_specular ? sp.sqrt_roughness : -1.f,
                                           sp.metallic, pass_row};
                list->SetGraphicsRoot32BitConstants(3, 1, &b.alpha_cutoff, 3);
                list->SetGraphicsRoot32BitConstants(3, sizeof blend / 4, &blend, kBatchBlendOffset);
                bound.pass = &pass;
                bound.pass_row = pass_row;
            }
            const ShadeMode mode = has_materials ? materials_.batch_mode[i] : ShadeMode::Flat;
            const u32 texture = has_materials ? materials_.batch_texture[i] : MaterialScene::kNoTexture;
            D3D12_GPU_DESCRIPTOR_HANDLE remapped{};
            if (remap_batch_texture(i, instance, texture, remapped)) {
                list->SetGraphicsRootDescriptorTable(2, remapped);
                bound.texture = kRemappedTexture;
                ++texture_binds;
            } else if (texture != bound.texture) {
                // Batches arrive grouped by asset, so consecutive submeshes often share a
                // texture and this skips the rebind. The saving is measured, not assumed:
                // PreviewStats::texture_binds is the number that actually happened.
                list->SetGraphicsRootDescriptorTable(
                    2, srv_gpu_at(texture == MaterialScene::kNoTexture ? kSrvDefaultTexture
                                                                       : kSrvFirstTexture + texture));
                bound.texture = texture;
                ++texture_binds;
            }
            if (static_cast<u32>(mode) != bound.mode) {
                bound.mode = static_cast<u32>(mode);
                list->SetGraphicsRoot32BitConstant(3, bound.mode, 0);
            }
        }
        // A backdrop row has no model mesh row: the word carries its lighting record's offset instead.
        const u32 row_word = batch.env_light != MeshBatch::kNoEnvLight ? batch.env_light : batch.mesh_row;
        if (row_word != bound.row) {
            bound.row = row_word;
            list->SetGraphicsRoot32BitConstant(3, bound.row, 1);
        }
    };
    const auto count_shade = [&](std::size_t i) {
        const ShadeMode mode = has_materials ? materials_.batch_mode[i] : ShadeMode::Flat;
        if (mode == ShadeMode::Textured) ++drew_textured;
        else if (mode == ShadeMode::Missing) ++drew_missing;
        else ++drew_flat;
    };
    // ECHO_D3D12_SPLIT_DRAWS=1 under WARP: every depth-prepass draw is submitted and waited for on its own,
    // after a stderr line naming it, so the draw that faults is the last line printed. Diagnosis only.
    static const bool split_draws = [] {
        char*       env = nullptr;
        std::size_t size = 0;
        if (_dupenv_s(&env, &size, "ECHO_D3D12_SPLIT_DRAWS") != 0 || env == nullptr) return false;
        std::free(env);
        return d3d12_use_warp();
    }();
    bool split_draws_now = false;
    bool jit_probed = false;
    const auto split_after_draw = [&](const char* what, std::size_t i, ID3D12PipelineState* pso, bool shade) {
        if (!split_fence_) device_->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(split_fence_.put()));
        if (!split_fence_ || FAILED(list->Close())) return;
        ID3D12CommandList* part[] = {list};
        std::fprintf(stderr, "d3d12-split-draw: %s %zu submitted\n", what, i);
        queue_->ExecuteCommandLists(1, part);
        queue_->Signal(split_fence_.get(), ++split_value_);
        while (split_fence_->GetCompletedValue() < split_value_) Sleep(1);
        std::fprintf(stderr, "d3d12-split-draw: %s %zu finished\n", what, i);
        list->Reset(slot.allocator.get(), nullptr);
        ID3D12DescriptorHeap* heaps[] = {srv_heap_.get()};
        list->SetDescriptorHeaps(1, heaps);
        bind_scene();
        list->OMSetRenderTargets(0, nullptr, FALSE, &dsv);
        set_pipeline_state(list, pso);
        begin_batches(shade);
    };
    // The sphere with the ball batch's material bindings, at the pipeline state given (null: the one bound).
    const auto draw_ball = [&](bool shade, ID3D12PipelineState* pso) {
        if (pso != nullptr) set_pipeline_state(list, pso);
        list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        list->IASetVertexBuffers(0, 1, &ball_vbv_);
        list->IASetIndexBuffer(&ball_ibv_);
        Bound bound;
        bind_batch(bound, ball_batch_, shade);
        list->SetGraphicsRootShaderResourceView(1, ball_instance_va_);
        list->DrawIndexedInstanced(ball_index_count_, 1, 0, 0, 0);
        list->IASetVertexBuffers(0, 1, &mesh_vbv);
        list->IASetIndexBuffer(&mesh_ibv);
    };
    // With a family, each batch draws with its program chunk's pipeline state; without, with the one bound.
    const auto draw_meshes = [&](bool shade, const auto& wanted, ForwardPso* family = nullptr) {
        if (!has_meshes) return;
        begin_batches(shade);
        const D3D12_GPU_VIRTUAL_ADDRESS base = meshes_gpu_.buffer.get()->GetGPUVirtualAddress();
        Bound bound;
        ID3D12PipelineState* bound_pso = nullptr;
        for (std::size_t i = 0; i < live_.mesh().batches.size(); ++i) {
            const MeshBatch& batch = live_.mesh().batches[i];
            const u32 instances = drawn_instances(batch);
            if (instances == 0) continue;   // every placement of the asset was deleted
            if (content_skips(i)) continue;
            if (!wanted(i)) continue;
            if (family != nullptr) {
                ID3D12PipelineState* pso = nullptr;
                if ((family == &pso_depth_clip_ || family == &pso_cascade_clip_) && clips_like_base_colour(pass_of(i))) {
                    pso = family == &pso_depth_clip_ ? pso_depth_alpha_.get() : pso_cascade_alpha_.get();
                    if (pso != nullptr && pso == pso_depth_alpha_.get()) ++stats_.depth_alpha_draws;
                }
                if (pso == nullptr) pso = forward_pso(*family, chunk_of(pass_of(i)));
                if (family == &pso_forward_ && shade && !replaying_ids) note_colour_shader(i, *family, pso);
                if (family == &pso_forward_ && shade && !replaying_ids && debug_pso != nullptr) pso = debug_pso;
                if (pso != bound_pso) {
                    set_pipeline_state(list, pso);
                    bound_pso = pso;
                }
            }
            const u32 first_run = shade ? batch_texture_run(i, 0, instances) : instances;
            bind_batch(bound, i, shade);
            if (shade && !replaying_ids) count_shade(i);
            // SV_InstanceID does NOT include StartInstanceLocation, so the instance run is selected
            // by moving the root SRV rather than by the draw argument. One 64-bit rebind per batch.
            list->SetGraphicsRootShaderResourceView(
                1, base + static_cast<UINT64>(batch.first_instance) * sizeof(GpuInstance));
            // Diagnosis: the first PS draw once under the selection early-out, which reads no resource. If WARP
            // still never finishes it, the time goes into compiling the pixel shader, not into executing it.
            if (split_draws_now && family != nullptr && !jit_probed) {
                jit_probed = true;
                list->SetGraphicsRoot32BitConstant(3, static_cast<UINT>(ShadeMode::Selection), 0);
                list->DrawIndexedInstanced(batch.index_count, instances, batch.first_index, batch.base_vertex, 0);
                std::fprintf(stderr, "d3d12-split-draw: jit probe: batch %zu under the selection early-out\n", i);
                split_after_draw("jit-probe", i, bound_pso, shade);
                list->SetGraphicsRoot32BitConstant(3, bound.mode, 0);
                list->SetGraphicsRootShaderResourceView(
                    1, base + static_cast<UINT64>(batch.first_instance) * sizeof(GpuInstance));
            }
            gpu_marker_batch(list, i, live_.mesh());
            list->DrawIndexedInstanced(batch.index_count, first_run, batch.first_index, batch.base_vertex, 0);
            for (u32 run_first = first_run; run_first < instances;) {
                const u32 run = batch_texture_run(i, run_first, instances - run_first);
                bind_batch(bound, i, shade, run_first);
                list->SetGraphicsRootShaderResourceView(
                    1, base + static_cast<UINT64>(batch.first_instance + run_first) * sizeof(GpuInstance));
                list->DrawIndexedInstanced(batch.index_count, run, batch.first_index, batch.base_vertex, 0);
                run_first += run;
            }
            if (split_draws_now) {
                std::fprintf(stderr,
                             "d3d12-split-draw: batch %zu family=%d first_instance=%u instances=%u (instance buffer %u of %u) "
                             "first_index=%u index_count=%u (index buffer %u) base_vertex=%lld (vertices %zu) row=%u env=%d\n",
                             i, family != nullptr ? 1 : 0, batch.first_instance, instances, meshes_gpu_.count,
                             static_cast<u32>(meshes_gpu_.capacity), batch.first_index, batch.index_count, mesh_index_count_,
                             static_cast<long long>(batch.base_vertex), live_.mesh().vertices.size(), bound.row,
                             batch.environment ? 1 : 0);
                if (family != nullptr) {
                    const BatchPass& pass = pass_of(i);
                    std::fprintf(stderr, "d3d12-split-draw: batch %zu pso=%s program=%u has_passes=%d pass_rows=%u bits_bound=%u\n", i,
                                 bound_pso == family->generic.get() ? "generic" : "chunk",
                                 pass.shader_program != nullptr ? pass.shader_program->id : ~0u, has_passes ? 1 : 0,
                                 static_cast<u32>(material_passes_capacity_), bound.bits);
                    const auto describe_texture = [&](const char* role, u32 t) {
                        if (t == MaterialScene::kNoTexture) return;
                        ID3D12Resource* r = t < textures_.size() ? textures_[t].get() : nullptr;
                        const D3D12_RESOURCE_DESC d = r != nullptr ? r->GetDesc() : D3D12_RESOURCE_DESC{};
                        const TextureUpload* up = t < materials_.textures.size() ? &materials_.textures[t] : nullptr;
                        std::fprintf(stderr,
                                     "d3d12-split-draw: batch %zu %s texture %u resource=%p fmt=%d %llux%u mips=%u written=%d "
                                     "stream_mips=%u inflight=%u pending=%d source fmt=%u %ux%u levels=%zu\n",
                                     i, role, t, static_cast<void*>(r), static_cast<int>(d.Format), static_cast<unsigned long long>(d.Width),
                                     d.Height, d.MipLevels, kSrvFirstTexture + t < srv_written_.size() ? srv_written_[kSrvFirstTexture + t] : -1,
                                     t < texture_mips_.size() ? texture_mips_[t] : 0u, t < texture_inflight_.size() ? texture_inflight_[t] : 0u,
                                     std::find(pending_textures_.begin(), pending_textures_.end(), t) != pending_textures_.end() ? 1 : 0,
                                     up != nullptr ? up->dxgi_format : 0u, up != nullptr ? up->width : 0u, up != nullptr ? up->height : 0u,
                                     up != nullptr ? up->levels.size() : std::size_t{0});
                    };
                    if (has_materials) {
                        std::fprintf(stderr, "d3d12-split-draw: batch %zu mode=%u bound.texture=%u bound.emissive=%u alpha_cutoff=%g\n", i,
                                     static_cast<u32>(materials_.batch_mode[i]), bound.texture, bound.emissive, pass.blend.alpha_cutoff);
                        describe_texture("base", materials_.batch_texture[i]);
                        if (i < materials_.batch_emissive_texture.size()) describe_texture("emissive", materials_.batch_emissive_texture[i]);
                        if (has_passes) {
                            for (const u32 map : materials_.batch_pass[i].maps) describe_texture("pass-map", map);
                        }
                    }
                }
                ID3D12PipelineState* pso = family != nullptr ? bound_pso : pso_depth_.get();
                split_after_draw("batch", i, pso, shade);
                bound = Bound{};
            }
        }
        if (ball_batch_ != kNoBallBatch && wanted(ball_batch_)) {
            ID3D12PipelineState* pso = nullptr;
            if (family != nullptr) {
                const BatchPass& pass = pass_of(ball_batch_);
                if ((family == &pso_depth_clip_ || family == &pso_cascade_clip_) && clips_like_base_colour(pass))
                    pso = family == &pso_depth_clip_ ? pso_depth_alpha_.get() : pso_cascade_alpha_.get();
                if (pso == nullptr) pso = forward_pso(*family, chunk_of(pass));
                if (family == &pso_forward_ && shade && !replaying_ids) note_colour_shader(ball_batch_, *family, pso);
            }
            draw_ball(shade, pso);
        }
    };
    const auto count_meshes = [&](Stage stage) {
        StageInfo& info = stages_[static_cast<UINT>(stage)];
        info.draws += static_cast<u32>(live_.mesh().batches.size());
        info.instances += live_.mesh().placements_drawn;
    };

    // Blended batches draw one instance at a time, bucket by bucket in the engine's order and back to
    // front within a bucket by the distance from the eye to each instance's submesh centre.
    const auto sort_blended = [&] {
        sorted_draws_.clear();
        if (!has_meshes || !has_passes) return;
        const MeshScene& mesh = live_.mesh();
        batch_centres_.resize(mesh.batches.size());
        for (std::size_t i = 0; i < mesh.batches.size(); ++i) {
            const MeshBatch& batch = mesh.batches[i];
            const u32 instances = drawn_instances(batch);
            if (instances == 0 || !draws_blended(pass_of(i))) continue;
            if (content_skips(i)) continue;
            BatchCentre& centre = batch_centres_[i];
            if (centre.first_index != batch.first_index || centre.index_count != batch.index_count
                || centre.base_vertex != batch.base_vertex) {
                f32 lo[3] = {FLT_MAX, FLT_MAX, FLT_MAX};
                f32 hi[3] = {-FLT_MAX, -FLT_MAX, -FLT_MAX};
                for (u32 k = 0; k < batch.index_count; ++k) {
                    const std::size_t v =
                        static_cast<std::size_t>(batch.base_vertex + static_cast<i64>(mesh.indices[batch.first_index + k]));
                    for (int a = 0; a < 3; ++a) {
                        lo[a] = std::min(lo[a], mesh.vertices[v].pos[a]);
                        hi[a] = std::max(hi[a], mesh.vertices[v].pos[a]);
                    }
                }
                centre = {batch.first_index, batch.index_count, batch.base_vertex,
                          {(lo[0] + hi[0]) * 0.5f, (lo[1] + hi[1]) * 0.5f, (lo[2] + hi[2]) * 0.5f}};
            }
            const Bucket bucket = bucket_of(pass_of(i));
            for (u32 k = 0; k < instances; ++k) {
                const u32 instance = batch.first_instance + k;
                const f32* w = mesh.instances[instance].world;
                const f32* c = centre.local;
                const f32  dx = w[0] * c[0] + w[1] * c[1] + w[2] * c[2] + w[3] - constants.camera_pos[0];
                const f32  dy = w[4] * c[0] + w[5] * c[1] + w[6] * c[2] + w[7] - constants.camera_pos[1];
                const f32  dz = w[8] * c[0] + w[9] * c[1] + w[10] * c[2] + w[11] - constants.camera_pos[2];
                sorted_draws_.push_back({static_cast<u8>(bucket), dx * dx + dy * dy + dz * dz, static_cast<u32>(i), instance});
            }
        }
        // Within a bucket, CGRenderParams+88 orders before distance (BD1): the backdrop's rings carry
        // 100-103 and the rest of the level 0.
        std::sort(sorted_draws_.begin(), sorted_draws_.end(), [&mesh](const SortedDraw& a, const SortedDraw& b) {
            if (a.bucket != b.bucket) return a.bucket < b.bucket;
            const i32 pa = mesh.batches[a.batch].sort_priority, pb = mesh.batches[b.batch].sort_priority;
            if (pa != pb) return pa < pb;
            if (a.distance_sq != b.distance_sq) return a.distance_sq > b.distance_sq;
            // Rows of one mesh can share a centre; without the batch their order would follow the list's length.
            if (a.instance != b.instance) return a.instance < b.instance;
            return a.batch < b.batch;
        });
    };
    u32 blended_draws = 0;
    const auto draw_sorted = [&](Bucket first, Bucket last) {
        if (ball_batch_ != kNoBallBatch) {
            const BatchPass& pass = pass_of(ball_batch_);
            const Bucket     bucket = bucket_of(pass);
            if (!draws_blended(pass) || bucket < first || bucket > last) return;
            ID3D12PipelineState* pso = replaying_ids ? draw_id_pso(pass, false) : blend_pso(pass, chunk_of(pass));
            if (pso != nullptr) draw_ball(true, pso);
            return;
        }
        if (sorted_draws_.empty()) return;
        begin_batches(true);
        const D3D12_GPU_VIRTUAL_ADDRESS base = meshes_gpu_.buffer.get()->GetGPUVirtualAddress();
        Bound                bound;
        ID3D12PipelineState* bound_pso = nullptr;
        u32                  marked_batch = ~0u;
        for (const SortedDraw& draw : sorted_draws_) {
            if (draw.bucket < static_cast<u8>(first) || draw.bucket > static_cast<u8>(last)) continue;
            const BatchPass&     pass = pass_of(draw.batch);
            ID3D12PipelineState* pso = replaying_ids ? draw_id_pso(pass, false) : blend_pso(pass, chunk_of(pass));
            if (pso == nullptr) continue;   // counted in blend_pso_failures
            if (!replaying_ids) note_colour_shader(draw.batch, blend_psos_.at(blend_pso_key(pass)), pso);
            if (!replaying_ids && debug_pso != nullptr) pso = debug_pso;
            if (pso != bound_pso) {
                set_pipeline_state(list, pso);
                bound_pso = pso;
            }
            const MeshBatch& batch = live_.mesh().batches[draw.batch];
            bind_batch(bound, draw.batch, true, draw.instance - batch.first_instance);
            if (draw.instance == batch.first_instance && !replaying_ids) count_shade(draw.batch);
            list->SetGraphicsRootShaderResourceView(1, base + static_cast<UINT64>(draw.instance) * sizeof(GpuInstance));
            if (draw.batch != marked_batch) {
                gpu_marker_batch(list, draw.batch, live_.mesh());
                marked_batch = draw.batch;
            }
            list->DrawIndexedInstanced(batch.index_count, 1, batch.first_index, batch.base_vertex, 0);
            if (!replaying_ids) ++blended_draws;
            if (replaying_ids && draws_blended(pass)) {
                if (ID3D12PipelineState* layer = draw_id_pso(pass, true)) {
                    set_pipeline_state(list, layer);
                    bound_pso = layer;
                    list->DrawIndexedInstanced(batch.index_count, 1, batch.first_index, batch.base_vertex, 0);
                }
            }
        }
    };

    {
        const auto bound_bytes = [&](const Tracked& buffer, UINT64 offset) -> UINT64 {
            ID3D12Resource* resource = buffer ? buffer.get() : constant_buffer_.get();
            const UINT64    width = resource->GetDesc().Width;
            return buffer && offset < width ? width - offset : buffer ? 0 : width;
        };
        const MeshScene& mesh = live_.mesh();
        std::vector<BoundRange> ranges;
        ranges.reserve(16);
        if (instance_count > 0) {
            ranges.push_back({"the marker instances", UINT64{instance_count} * sizeof(GpuInstance), bound_bytes(markers_gpu_.buffer, 0)});
        }
        u32         last_instance = 0, last_index = 0, last_layer_row = 0;
        u64         texture_slots_needed = 0;
        std::size_t vertex_overrun = 0;
        if (has_meshes) {
            for (std::size_t i = 0; i < mesh.batches.size(); ++i) {
                const MeshBatch& batch = mesh.batches[i];
                const u32        instances = drawn_instances(batch);
                if (instances == 0) continue;
                last_instance = std::max(last_instance, batch.first_instance + instances);
                last_index = std::max(last_index, batch.first_index + batch.index_count);
                if (batch.base_vertex < 0 || static_cast<std::size_t>(batch.base_vertex) >= mesh.vertices.size()) vertex_overrun = i + 1;
                if (has_laws && (materials_.batch_law[i].flags & codecs::kLawLayered) != 0)
                    last_layer_row = std::max(last_layer_row, materials_.batch_law[i].layer_row + 1);
                if (has_materials) {
                    const auto note_texture = [&](u32 texture) {
                        if (texture != MaterialScene::kNoTexture) texture_slots_needed = std::max(texture_slots_needed, u64{texture} + 1);
                    };
                    note_texture(materials_.batch_texture[i]);
                    if (i < materials_.batch_emissive_texture.size()) note_texture(materials_.batch_emissive_texture[i]);
                    if (has_passes) {
                        for (const u32 map : materials_.batch_pass[i].maps) note_texture(map);
                    }
                }
            }
            ranges.push_back({"a mesh batch's instance run", UINT64{last_instance} * sizeof(GpuInstance),
                              std::min<UINT64>(UINT64{meshes_gpu_.count} * sizeof(GpuInstance), bound_bytes(meshes_gpu_.buffer, 0))});
            ranges.push_back({"a mesh batch's index range", UINT64{last_index} * sizeof(u32), UINT64{mesh_index_count_} * sizeof(u32)});
            ranges.push_back({"a mesh batch's base vertex", vertex_overrun, 0});
            if (has_passes && material_passes_cpu_ != nullptr) {
                ranges.push_back({"the material-pass rows", UINT64{mesh.batches.size() + kCanvasPassRows} * sizeof(MaterialPassGpu),
                                  std::min<UINT64>(UINT64{material_passes_capacity_} * sizeof(MaterialPassGpu),
                                                   bound_bytes(material_passes_buffer_, material_passes_slice))});
                ranges.push_back({"the material-pass parameters",
                                  UINT64{material_passes_capacity_} * sizeof(MaterialPassGpu) + UINT64{pass_params_cpu_.size()} * sizeof(f32),
                                  std::min<UINT64>(material_pass_slice_bytes(), bound_bytes(material_passes_buffer_, material_passes_slice))});
            }
            // A descriptor-heap slot the frame never wrote holds whatever bytes the heap was created with: the
            // adapter reads a garbage view. Every texture a drawn batch names must sit in a written slot.
            const u64 texture_slots_written = std::min<u64>(textures_.size(), srv_capacity_ > kSrvFirstTexture ? srv_capacity_ - kSrvFirstTexture : 0);
            ranges.push_back({"a drawn batch's material textures", texture_slots_needed, texture_slots_written, "texture slots"});
            ranges.push_back({"the layered-law rows", UINT64{last_layer_row} * sizeof(codecs::MaterialLayerLaws),
                              last_layer_row == 0 ? 0
                                                  : std::min<UINT64>(UINT64{batch_layers_capacity_} * sizeof(codecs::MaterialLayerLaws),
                                                                     bound_bytes(batch_layers_buffer_, batch_layers_slice))});
        }
        if (constants.gi_enabled != 0) {
            u64 last_row = 0;
            const std::vector<u32>& runs = lightmaps_.placement_rows;
            for (std::size_t p = 0; p + kLightmapPlacementWords <= runs.size(); p += kLightmapPlacementWords)
                last_row = std::max<u64>(last_row, u64{runs[p]} + runs[p + 1]);
            ranges.push_back({"the lightmap placement runs", UINT64{constants.lm_placement_count} * kLightmapPlacementWords * 4,
                              bound_bytes(lightmap_buffers_[0], 0)});
            ranges.push_back({"the lightmap row records", last_row * 4, std::min<UINT64>(lightmaps_.row_records.size() * 4, bound_bytes(lightmap_buffers_[1], 0))});
            ranges.push_back({"the lightmap UV pool", UINT64{constants.lm_pool_vertices} * 4, bound_bytes(lightmap_buffers_[2], 0)});
        }
        ranges.push_back({"the placement volumes", UINT64{constants.volume_placement_count} * 4, bound_bytes(lightmap_buffers_[kVolumeBuffer], 0)});
        ranges.push_back({"the volume rows", UINT64{constants.volume_count} * 5 * 16, constants.volume_count == 0 ? 0 : bound_bytes(volume_rows_, 0)});
        ranges.push_back({"the runtime lights",
                          (UINT64{constants.rt_light_count} + constants.rt_level_slots) * sizeof(RuntimeLightGpu),
                          constants.rt_light_count + constants.rt_level_slots == 0
                              ? 0
                              : std::min<UINT64>(UINT64{runtime_lights_capacity_} * sizeof(RuntimeLightGpu),
                                                 bound_bytes(runtime_lights_buffer_, runtime_lights_slice))});
        ranges.push_back({"the primary lights", constants.rt_primary_count, constants.rt_light_count});
        ranges.push_back({"the probe boxes", UINT64{constants.probe_count} * sizeof(ProbeGpuBox), bound_bytes(lightmap_buffers_[kProbeBoxBuffer], 0)});
        ranges.push_back({"the placement probes", UINT64{constants.probe_placement_count} * 4, bound_bytes(lightmap_buffers_[kProbeBuffer], 0)});
        ranges.push_back({"the backdrop lighting words", UINT64{constants.env_light_words} * 4, bound_bytes(mesh_env_light_, 0)});
        if (constants.decal_max_per_cluster != 0) {
            const UINT64 tiles_y = constants.decal_cluster_x == 0 ? 0 : constants.decal_cluster_xy / constants.decal_cluster_x;
            ranges.push_back({"the decal cluster columns", (UINT64{width} + 15) / 16, constants.decal_cluster_x});
            ranges.push_back({"the decal cluster rows", (UINT64{height} + 15) / 16, tiles_y});
            ranges.push_back({"the decal clusters",
                              kDecalRecordsBytes + (UINT64{constants.decal_elem_masks_offset} + UINT64{constants.decal_cluster_xy} * 16) * 4,
                              std::min<UINT64>(decal_slice_bytes_, bound_bytes(decal_buffer_, UINT64{frame_index_} * decal_slice_bytes_))});
        }
        const std::size_t slots_bound = std::min<std::size_t>(kSrvFirstTexture + textures_.size(), srv_capacity_);
        if (face != nullptr && !capture_plant_done_ && capture_plant() == CapturePlant::unwritten_slot && slots_bound > 0) {
            capture_plant_done_ = true;
            srv_written_[slots_bound - 1] = 0;
        }
        const FrameRefusal refusal = frame_binding_refusal(ranges, srv_written_, slots_bound);
        if (!refusal.message.empty()) {
            const std::size_t unwritten = first_unwritten_slot(srv_written_, slots_bound);
            if (unwritten < slots_bound) std::fprintf(stderr, "RND.FRAME.SLOTS: slot %zu is %s\n", unwritten, srv_slot_name(static_cast<UINT>(unwritten)).c_str());
            list->Close();
            bindings_refused_ = true;
            status.add(blocking(std::string(refusal.code), refusal.message));
            return status;
        }
    }

    const auto stage_index = [](Stage s) { return static_cast<UINT>(s); };
    // ECHO_D3D12_SPLIT_STAGES=1 under WARP: each stage boundary submits and waits for the work so far, so
    // a stage that faults or never finishes is named by the last stderr line. Diagnosis only.
    static const bool split_stages = [] {
        char*       env = nullptr;
        std::size_t size = 0;
        if (_dupenv_s(&env, &size, "ECHO_D3D12_SPLIT_STAGES") != 0 || env == nullptr) return false;
        std::free(env);
        return d3d12_use_warp();
    }();
    const bool capture_frame = sink != Sink::Present && sink != Sink::External
                               && (face != nullptr || capture_residency_ != CaptureResidency::Streaming);
    const auto begin = [&](Stage s) {
        if (split_stages) {
            if (!split_fence_) device_->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(split_fence_.put()));
            if (split_fence_ && SUCCEEDED(list->Close())) {
                ID3D12CommandList* part[] = {list};
                std::fprintf(stderr, "d3d12-split: submitting work before stage %u\n", stage_index(s));
                queue_->ExecuteCommandLists(1, part);
                queue_->Signal(split_fence_.get(), ++split_value_);
                while (split_fence_->GetCompletedValue() < split_value_) Sleep(1);
                std::fprintf(stderr, "d3d12-split: work before stage %u finished\n", stage_index(s));
                list->Reset(slot.allocator.get(), nullptr);
                ID3D12DescriptorHeap* heaps[] = {srv_heap_.get()};
                list->SetDescriptorHeaps(1, heaps);
            }
        }
        stamp(list, stage_index(s) * 2);
        gpu_event_begin(list, stage_template()[stage_index(s)].name);
    };
    const auto end = [&](Stage s) {
        list->EndEvent();
        stamp(list, stage_index(s) * 2 + 1);
    };

    // ── Stage 0, cull/light-bin — EMPTY. `05` §4: the game's own 9 compute dispatches go here. ──
    begin(Stage::CullLightBin);
    end(Stage::CullLightBin);

    // ── Stage 1, shadow: the primary light's cascades ──────────────────────────────────────────
    begin(Stage::Shadow);
    if (cascades.count != 0) {
        const u32 shown_textured = drew_textured, shown_flat = drew_flat, shown_missing = drew_missing;
        const D3D12_VIEWPORT cascade_viewport{0.f, 0.f, static_cast<FLOAT>(kCascadeResolution),
                                              static_cast<FLOAT>(kCascadeResolution), 0.f, 1.f};
        const D3D12_RECT cascade_scissor{0, 0, static_cast<LONG>(kCascadeResolution), static_cast<LONG>(kCascadeResolution)};
        const D3D12_CPU_DESCRIPTOR_HANDLE cascade_target = cascade_dsv();
        const CascadeBlur blur = cascade_blur(runtime_lights_.primary_filter_size);
        const UINT groups = (kCascadeResolution + 7) / 8;
        const auto dispatch = [&](ID3D12PipelineState* pso, UINT srv, UINT uav, const u32 (&pass)[4]) {
            set_pipeline_state(list, pso);
            list->SetComputeRoot32BitConstants(0, 4, pass, 0);
            list->SetComputeRootDescriptorTable(1, srv_gpu_at(kSrvCascadeDepth));
            list->SetComputeRootDescriptorTable(2, srv_gpu_at(srv));
            list->SetComputeRootDescriptorTable(3, srv_gpu_at(uav));
            list->Dispatch(groups, groups, 1);
        };
        u32 width_bits;
        std::memcpy(&width_bits, &blur.width, sizeof width_bits);
        cascade_moments_.barrier(list, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        for (u32 c = 0; c < cascades.count; ++c) {
            cascade_depth_.barrier(list, D3D12_RESOURCE_STATE_DEPTH_WRITE);
            list->ClearDepthStencilView(cascade_target, D3D12_CLEAR_FLAG_DEPTH, 1.f, 0, 0, nullptr);
            list->OMSetRenderTargets(0, nullptr, FALSE, &cascade_target);
            bind_scene();
            list->SetGraphicsRootConstantBufferView(0, constant_buffer_.get()->GetGPUVirtualAddress() + frame_constants_offset(frame_index_, 1 + c));
            list->RSSetViewports(1, &cascade_viewport);
            list->RSSetScissorRects(1, &cascade_scissor);
            // The backdrop casts no shadow: its r = 478 shell encloses the sun's view of the arena.
            const auto casts = [&](std::size_t i) {
                const MeshBatch& batch = live_.mesh().batches[i];
                if (batch.environment) return false;
                if (batch.canvas_receiver && canvas_receivers_drawn()) return true;
                if (batch.canvas_receiver && !batch.unscripted_instance_model) return false;
                if (batch.instance_model) return instance_models_;
                return !batch.unscripted_instance_model || unscripted_instance_models_ || show_hidden;
            };
            set_pipeline_state(list, pso_cascade_depth_.get());
            draw_meshes(false, [&](std::size_t i) {
                const BatchPass& pass = pass_of(i);
                return casts(i) && writes_prepass_depth(pass.material_type) && bucket_of(pass) != Bucket::AlphaTested;
            });
            draw_meshes(true, [&](std::size_t i) { return casts(i) && bucket_of(pass_of(i)) == Bucket::AlphaTested; },
                        &pso_cascade_clip_);
            count_meshes(Stage::Shadow);

            cascade_depth_.barrier(list, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            list->SetComputeRootSignature(cascade_root_.get());
            if (!blur.enabled) {
                dispatch(pso_cascade_moments_.get(), kSrvCascadeScratch, kUavCascadeMoments, {c, 0, 0, width_bits});
                continue;
            }
            dispatch(pso_cascade_moments_.get(), kSrvCascadeScratch, kUavCascadeScratch, {0, 0, 0, width_bits});
            cascade_scratch_[0].barrier(list, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            dispatch(pso_cascade_blur_.get(), kSrvCascadeScratch, kUavCascadeScratch + 1, {0, 0, blur.radius, width_bits});
            cascade_scratch_[1].barrier(list, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            dispatch(pso_cascade_blur_.get(), kSrvCascadeScratch + 1, kUavCascadeMoments, {c, 1, blur.radius, width_bits});
            cascade_scratch_[0].barrier(list, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            cascade_scratch_[1].barrier(list, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        }
        cascade_moments_.barrier(list, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        drew_textured = shown_textured;
        drew_flat = shown_flat;
        drew_missing = shown_missing;
    }
    end(Stage::Shadow);

    // ── Stage 2, depth prepass ──────────────────────────────────────────────────────────────────
    begin(Stage::DepthPrepass);
    depth_target_.barrier(list, D3D12_RESOURCE_STATE_DEPTH_WRITE);
    list->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, kDepthClear, 0, 0, nullptr);
    if (instance_count > 0) {
        list->OMSetRenderTargets(0, nullptr, FALSE, &dsv);
        bind_scene();
        set_pipeline_state(list, pso_depth_.get());
        list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        list->IASetVertexBuffers(0, 1, &cube_vbv);
        list->IASetIndexBuffer(&cube_ibv);
        list->DrawIndexedInstanced(cube_index_count_, instance_count, 0, 0, 0);
        stages_[stage_index(Stage::DepthPrepass)].draws = 1;
        stages_[stage_index(Stage::DepthPrepass)].instances = instance_count;
        if (split_draws) {
            std::fprintf(stderr, "d3d12-split-draw: markers instances=%u (marker buffer %u of %u)\n", instance_count,
                         markers_gpu_.count, static_cast<u32>(markers_gpu_.capacity));
            split_after_draw("markers", 0, pso_depth_.get(), false);
        }
    }
    split_draws_now = split_draws;
    if (has_meshes) {
        list->OMSetRenderTargets(0, nullptr, FALSE, &dsv);
        bind_scene();
        set_pipeline_state(list, pso_depth_.get());
        draw_meshes(false, [&](std::size_t i) {
            const BatchPass& pass = pass_of(i);
            return writes_prepass_depth(pass.material_type) && bucket_of(pass) != Bucket::AlphaTested;
        });
        depth_prepass = true;
        draw_meshes(true, [&](std::size_t i) { return bucket_of(pass_of(i)) == Bucket::AlphaTested; }, &pso_depth_clip_);
        depth_prepass = false;
        count_meshes(Stage::DepthPrepass);
    }
    split_draws_now = false;
    // "Fill Non-MSAA Depth" (CGRenderPassPrepass): without MSAA the engine copies k_default_depth into
    // k_non_msaa_depth right after its prepass buckets, so it holds opaque and alpha-tested depth only.
    depth_target_.barrier(list, D3D12_RESOURCE_STATE_COPY_SOURCE);
    scene_depth_.barrier(list, D3D12_RESOURCE_STATE_COPY_DEST);
    list->CopyResource(scene_depth_.get(), depth_target_.get());
    scene_depth_.barrier(list, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    depth_target_.barrier(list, D3D12_RESOURCE_STATE_DEPTH_WRITE);
    run_hooks(&PreviewExtension::after_depth);
    end(Stage::DepthPrepass);

    // ── Stage 3, forward opaque ─────────────────────────────────────────────────────────────────
    begin(Stage::ForwardOpaque);
    hdr_target_.barrier(list, D3D12_RESOURCE_STATE_RENDER_TARGET);
    list->OMSetRenderTargets(1, &hdr_rtv, FALSE, &dsv);
    constexpr FLOAT kOverdrawClear[4] = {0.f, 0.f, 0.f, 1.f};   // layers add up from black
    std::array<f32, 4> background = options_.clear_colour;
    if (work_light)
        for (std::size_t i = 0; i < 3; ++i) background[i] /= kWorkLight;   // the resolve scales it back
    list->ClearRenderTargetView(hdr_rtv, debug.pipeline == DebugPipeline::Additive ? kOverdrawClear : background.data(), 0, nullptr);
    if (instance_count > 0) {
        bind_scene();
        set_pipeline_state(list, debug_pso != nullptr ? debug_pso : forward_pso(pso_forward_, kNoChunk));
        list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        list->IASetVertexBuffers(0, 1, &cube_vbv);
        list->IASetIndexBuffer(&cube_ibv);
        list->DrawIndexedInstanced(cube_index_count_, instance_count, 0, 0, 0);
        stages_[stage_index(Stage::ForwardOpaque)].draws = 1;
        stages_[stage_index(Stage::ForwardOpaque)].instances = instance_count;
    }
    sorted_draws_.clear();
    if (has_meshes) {
        bind_scene();
        sort_blended();
        draw_sorted(Bucket::Skirt, Bucket::Skirt);
        draw_meshes(true, [&](std::size_t i) { return !draws_blended(pass_of(i)); }, &pso_forward_);
        count_meshes(Stage::ForwardOpaque);
        draw_sorted(Bucket::Opaque, Bucket::PostAA);
    }
    // The stale-lighting hatch and the selection outline redraw whole placements over the opaque
    // pass, each with one flat shade mode. Neither belongs in a thumbnail.
    const auto overdraw = [&](std::span<const u32> placements, ID3D12PipelineState* pso, ShadeMode mode) {
        u32 draws = 0;
        bind_scene();
        set_pipeline_state(list, pso);
        list->SetGraphicsRoot32BitConstant(3, static_cast<UINT>(mode), 0);
        list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        list->IASetVertexBuffers(0, 1, &mesh_vbv);
        list->IASetIndexBuffer(&mesh_ibv);
        const D3D12_GPU_VIRTUAL_ADDRESS base = meshes_gpu_.buffer.get()->GetGPUVirtualAddress();
        for (u32 placement : placements) {
            const u32 slot_index = live_.mesh_slot(placement);
            if (slot_index == LiveScene::kNone) continue;
            list->SetGraphicsRootShaderResourceView(1, base + static_cast<UINT64>(slot_index) * sizeof(GpuInstance));
            for (const MeshBatch& batch : live_.group_batches(placement)) {
                list->DrawIndexedInstanced(batch.index_count, 1, batch.first_index, batch.base_vertex, 0);
                ++draws;
            }
        }
        return draws;
    };
    u32 hatch_draws = 0;
    u32 hidden_hatch_draws = 0;
    if (selection_outline && has_meshes && !live_.hatched_placements().empty()) {
        hatch_draws = overdraw(live_.hatched_placements(), forward_pso(pso_forward_, kNoChunk), ShadeMode::StaleHatch);
    }
    // What the game leaves out is marked where it is drawn, so it is never taken for in-game content.
    if (show_hidden && has_meshes) {
        bind_scene();
        set_pipeline_state(list, forward_pso(pso_forward_, kNoChunk));
        list->SetGraphicsRoot32BitConstant(3, static_cast<UINT>(ShadeMode::HiddenInGame), 0);
        list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        list->IASetVertexBuffers(0, 1, &mesh_vbv);
        list->IASetIndexBuffer(&mesh_ibv);
        const D3D12_GPU_VIRTUAL_ADDRESS base = meshes_gpu_.buffer.get()->GetGPUVirtualAddress();
        for (const MeshBatch& batch : live_.mesh().batches) {
            u32 first = batch.first_instance;
            u32 count = 0;
            if (batch.unscripted_instance_model && !unscripted_instance_models_ && !(batch.canvas_receiver && canvas_receivers_drawn())) {
                count = batch.instance_count;
            } else if (batch.skinned && batch.run_count > batch.instance_count) {
                first += batch.instance_count;
                count = batch.run_count - batch.instance_count;
            }
            if (count == 0) continue;
            list->SetGraphicsRootShaderResourceView(1, base + static_cast<UINT64>(first) * sizeof(GpuInstance));
            list->DrawIndexedInstanced(batch.index_count, count, batch.first_index, batch.base_vertex, 0);
            ++hidden_hatch_draws;
        }
    }
    u32 outline_draws = 0;
    const std::span<const u32> outlined = !highlight_placements_.empty() ? std::span<const u32>(highlight_placements_)
                                        : selection_outline              ? live_.selected_placements()
                                                                         : std::span<const u32>();
    if (has_meshes && !outlined.empty()) {
        outline_draws = overdraw(outlined, selection_line_only_ ? pso_silhouette_.get() : pso_outline_.get(), ShadeMode::Selection);
    }
    end(Stage::ForwardOpaque);

    // Render sanity's draw ids: the mesh draws again in the same order over the same depth (the forward
    // pass writes none), each writing its id where it passed the depth test and its own discards.
    if (draw_ids) {
        const D3D12_CPU_DESCRIPTOR_HANDLE id_rtv = rtv_at(kRtvDrawIds);
        const FLOAT no_draw[4] = {0.f, 0.f, 0.f, 0.f};
        draw_id_target_.barrier(list, D3D12_RESOURCE_STATE_RENDER_TARGET);
        list->OMSetRenderTargets(1, &id_rtv, FALSE, &dsv);
        list->ClearRenderTargetView(id_rtv, no_draw, 0, nullptr);
        ID3D12PipelineState* opaque_ids = draw_id_pso(kForwardOpaque, false);
        if (has_meshes && opaque_ids != nullptr) {
            replaying_ids = true;
            bind_scene();
            draw_sorted(Bucket::Skirt, Bucket::Skirt);
            set_pipeline_state(list, opaque_ids);
            draw_meshes(true, [&](std::size_t i) { return !draws_blended(pass_of(i)); });
            draw_sorted(Bucket::Opaque, Bucket::PostAA);
            replaying_ids = false;
        }
        list->OMSetRenderTargets(1, &hdr_rtv, FALSE, &dsv);
    }

    // Extensions draw into the bound HDR target over the opaque depth, here and in overlay().
    run_hooks(&PreviewExtension::post_opaque);
    list->OMSetRenderTargets(1, &hdr_rtv, FALSE, &dsv);

    // ── Stage 4, decals — EMPTY. ────────────────────────────────────────────────────────────────
    begin(Stage::Decals);
    end(Stage::Decals);

    // ── Stage 5, translucent. Holds the EDITOR OVERLAY, not the game's translucent pass. ────────
    begin(Stage::Translucent);
    // The game's "Light Shafts" passes come after every translucent and particle pass.
    u32 volume_light_draws = 0;
    // The stock shaft PS marches along eye-to-pixel rays and rebuilds the scene point as v.xy / v.z * depth, both
    // perspective-only (volumelight.hlsli), so a flat view has no shafts it could draw truthfully.
    if (light_shafts_ && debug.frame_bits == 0 && face == nullptr && ball_batch_ == kNoBallBatch && !volume_lights_.empty() && !is_orthographic(view_proj)) {
        // The stock shafts read k_lowres_depth, filled after every opaque pass. The preview draws them at full
        // resolution, so they read a full-size copy of the depth their own depth test uses. The prepass copy
        // lacks forward-only meshes, and the march ran past them to a hard edge at the volume's face.
        depth_target_.barrier(list, D3D12_RESOURCE_STATE_COPY_SOURCE);
        shaft_depth_.barrier(list, D3D12_RESOURCE_STATE_COPY_DEST);
        list->CopyResource(shaft_depth_.get(), depth_target_.get());
        shaft_depth_.barrier(list, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        depth_target_.barrier(list, D3D12_RESOURCE_STATE_DEPTH_WRITE);
        const VolumeLightPass::View light_view{cam.view(), cam.proj(aspect), eye, cam.znear, depth_linearisation(view_proj, eye)};
        const Status lit = volume_lights_.record(list, frame_index_, light_view, srv_gpu_at(kSrvShaftDepth), volume_light_draws);
        for (const Diagnostic& d : lit.diagnostics()) status.add(d);
    }
    if (overlay_count > 0 && face == nullptr && !game_view_ && ball_batch_ == kNoBallBatch) {
        const D3D12_VERTEX_BUFFER_VIEW line_vbv{overlay_va,
                                                overlay_count * static_cast<UINT>(sizeof(LineVertex)),
                                                static_cast<UINT>(sizeof(LineVertex))};
        bind_scene();
        set_pipeline_state(list, pso_overlay_.get());
        list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_LINELIST);
        list->IASetVertexBuffers(0, 1, &line_vbv);
        list->DrawInstanced(overlay_count, 1, 0, 0);
        stages_[stage_index(Stage::Translucent)].draws = 1;
        stages_[stage_index(Stage::Translucent)].instances = overlay_count / 2;
    }
    if (ball_batch_ == kNoBallBatch) run_hooks(&PreviewExtension::overlay);
    list->OMSetRenderTargets(1, &hdr_rtv, FALSE, &dsv);
    end(Stage::Translucent);

    // ── Stages 6-9, fog / bloom / tonemap / grade — EMPTY. See frame_graph.hpp for why a
    //    placeholder tone curve would be a fabricated constant rather than a placeholder. ────────
    begin(Stage::Fog);
    end(Stage::Fog);
    begin(Stage::Bloom);
    // RenderBloom's gate: the level's magnitude, and a look to take the exposure from.
    // A ball capture is the sphere alone: its bloom would spread the sphere over the clear around it.
    const bool bloom_runs = bloom_ && !work_light && look_.apply && look_.bloom_magnitude > kBloomMagnitudeFloor && ball_batch_ == kNoBallBatch;
    if (bloom_runs) {
        list->SetGraphicsRootSignature(bloom_root_.get());
        list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        hdr_target_.barrier(list, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        const auto pass = [&](ID3D12PipelineState* pso, UINT source, Tracked& from, Tracked& to, UINT rtv,
                              const BloomConstants& constants) {
            from.barrier(list, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            to.barrier(list, D3D12_RESOURCE_STATE_RENDER_TARGET);
            const D3D12_RESOURCE_DESC desc = to.get()->GetDesc();
            const D3D12_VIEWPORT      view{0.f, 0.f, static_cast<f32>(desc.Width), static_cast<f32>(desc.Height), 0.f, 1.f};
            const D3D12_RECT          rect{0, 0, static_cast<LONG>(desc.Width), static_cast<LONG>(desc.Height)};
            const D3D12_CPU_DESCRIPTOR_HANDLE target = rtv_at(rtv);
            list->OMSetRenderTargets(1, &target, FALSE, nullptr);
            list->RSSetViewports(1, &view);
            list->RSSetScissorRects(1, &rect);
            set_pipeline_state(list, pso);
            list->SetGraphicsRoot32BitConstants(0, sizeof(BloomConstants) / 4, &constants, 0);
            list->SetGraphicsRootDescriptorTable(1, srv_gpu_at(source));
            list->DrawInstanced(3, 1, 0, 0);
            ++stages_[stage_index(Stage::Bloom)].draws;
        };
        BloomConstants threshold;
        threshold.source_scale = std::exp2(look_.exposure_ev - look_.bloom_exposure);
        const BloomConstants resample;
        const u32            iterations = std::min(look_.bloom_blur_iterations, kBloomMaxIterations);
        pass(pso_bloom_threshold_.get(), kSrvHdrSource, hdr_target_, bloom_half_, kRtvBloomHalf, threshold);
        pass(pso_bloom_resample_.get(), kSrvBloomHalf, bloom_half_, bloom_quarter_, kRtvBloomQuarter, resample);
        if (look_.bloom_flags & 1u) {
            const BloomConstants horizontal = bloom_blur_constants(look_.bloom_spread, 1, 0);
            const BloomConstants vertical = bloom_blur_constants(look_.bloom_spread, 0, 1);
            for (u32 i = 0; i < iterations; ++i) {
                pass(pso_bloom_blur_.get(), kSrvBloomQuarter, bloom_quarter_, bloom_scratch_, kRtvBloomScratch, horizontal);
                pass(pso_bloom_blur_.get(), kSrvBloomScratch, bloom_scratch_, bloom_quarter_, kRtvBloomQuarter, vertical);
            }
            pass(pso_bloom_resample_.get(), kSrvBloomQuarter, bloom_quarter_, bloom_half_, kRtvBloomHalf, resample);
        } else {
            // The low-quality chain: the scratch target is k_bloom_upscale. Even passes read k_bloom_downscale
            // and odd ones read k_bloom_upscale, so every count leaves the result in k_bloom_upscale.
            const auto kawase = [&](u32 pass_index) {
                BloomConstants constants;
                constants.kawase_offset = kKawasePassOffsets[pass_index];
                if (pass_index % 2 == 0) {
                    pass(pso_bloom_kawase_.get(), kSrvBloomQuarter, bloom_quarter_, bloom_scratch_, kRtvBloomScratch, constants);
                } else {
                    pass(pso_bloom_kawase_.get(), kSrvBloomScratch, bloom_scratch_, bloom_quarter_, kRtvBloomQuarter, constants);
                }
            };
            // The engine runs all five passes once per two iterations, then the first three for an
            // odd count, and the first pass alone for zero.
            for (u32 i = 0; i < iterations; i += 2) {
                for (u32 p = 0; p < std::size(kKawasePassOffsets); ++p) kawase(p);
            }
            if (iterations % 2 == 1) {
                for (u32 p = 0; p < 3; ++p) kawase(p);
            } else if (iterations == 0) {
                kawase(0);
            }
            pass(pso_bloom_resample_.get(), kSrvBloomScratch, bloom_scratch_, bloom_half_, kRtvBloomHalf, resample);
        }
    }
    bloom_half_.barrier(list, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    end(Stage::Bloom);
    begin(Stage::Tonemap);
    end(Stage::Tonemap);
    begin(Stage::Grade);
    end(Stage::Grade);

    // ── Stage 10, display resolve: HDR -> display, sRGB encode by the render target view only ───
    begin(Stage::DisplayResolve);
    hdr_target_.barrier(list, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    if (sink == Sink::External) {
        const D3D12_RESOURCE_BARRIER to_target =
            transition(external->texture, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                       D3D12_RESOURCE_STATE_RENDER_TARGET);
        list->ResourceBarrier(1, &to_target);
        list->OMSetRenderTargets(1, &external->rtv, FALSE, nullptr);
    } else {
        display_target_.barrier(list, D3D12_RESOURCE_STATE_RENDER_TARGET);
        list->OMSetRenderTargets(1, &display_rtv, FALSE, nullptr);
    }
    list->RSSetViewports(1, &viewport);
    list->RSSetScissorRects(1, &scissor);
    list->SetGraphicsRootSignature(resolve_root_.get());
    list->SetGraphicsRootDescriptorTable(0, srv_gpu_at(kSrvHdrSource));
    list->SetGraphicsRootDescriptorTable(2, srv_gpu_at(kSrvBloomHalf));
    const f32 bloom_magnitude = bloom_runs ? look_.bloom_magnitude : 0.f;
    list->SetGraphicsRoot32BitConstants(3, 1, &bloom_magnitude, 0);
    list->SetGraphicsRootConstantBufferView(1, constant_buffer_.get()->GetGPUVirtualAddress() + frame_constants_offset(frame_index_, 0));
    set_pipeline_state(list, pso_resolve_.get());
    list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    list->DrawInstanced(3, 1, 0, 0);   // the fullscreen triangle is generated from SV_VertexID
    stages_[stage_index(Stage::DisplayResolve)].draws = 1;
    if (selection_outline && (face_fill_va_ != 0 || face_lines_va_ != 0)) {
        list->OMSetRenderTargets(1, sink == Sink::External ? &external->rtv : &display_rtv, FALSE, &dsv);
        bind_scene();
        const auto draw_face = [&](ID3D12PipelineState* pso, D3D_PRIMITIVE_TOPOLOGY topology, D3D12_GPU_VIRTUAL_ADDRESS va,
                                   std::size_t count) {
            if (va == 0) return;
            const D3D12_VERTEX_BUFFER_VIEW vbv{va, static_cast<UINT>(count * sizeof(FaceOverlayVertex)),
                                               static_cast<UINT>(sizeof(FaceOverlayVertex))};
            set_pipeline_state(list, pso);
            list->IASetPrimitiveTopology(topology);
            list->IASetVertexBuffers(0, 1, &vbv);
            list->DrawInstanced(static_cast<UINT>(count), 1, 0, 0);
            ++stages_[stage_index(Stage::DisplayResolve)].draws;
        };
        draw_face(pso_face_fill_.get(), D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST, face_fill_va_, face_fill_.size());
        draw_face(pso_face_line_.get(), D3D_PRIMITIVE_TOPOLOGY_LINELIST, face_lines_va_, face_lines_.size());
    }
    // UI_GIZMOS G3: editor chrome like the outline, so never in HDR captures; after the resolve, so bloom never sees it.
    // COLLVIS: the collision view is chrome like the wires, drawn the same way just before them.
    GizmoWirePass::Drawn  wires_drawn;
    CollisionPass::Drawn  collision_drawn;
    const bool            chrome = selection_outline && sink != Sink::ReadbackWithSource;
    const bool            draw_collision = chrome && collision_.has_view();
    const bool            draw_wires = chrome && (view_layers_ & kViewMarkers) != 0 && !gizmo_wires_.empty();
    if (draw_collision || draw_wires) {
        // The wires blend in display space, so a line at alpha 0.30 reads as 0.30 over any background; through the
        // sRGB view the blend ran in linear light and a 0.30 line over the dark arena read as about 0.58.
        D3D12_RENDER_TARGET_VIEW_DESC unorm{};
        unorm.Format = kDisplayFormat;
        unorm.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
        const D3D12_CPU_DESCRIPTOR_HANDLE wire_rtv = rtv_at(kRtvGizmoWires);
        device_->CreateRenderTargetView(sink == Sink::External ? external->texture : display_target_.get(), &unorm, wire_rtv);
        list->OMSetRenderTargets(1, &wire_rtv, FALSE, &dsv);
    }
    const Status collided = collision_.record(list, draw_collision, view_proj, eye, retired_, fence_next_, collision_drawn);
    for (const Diagnostic& d : collided.diagnostics()) status.add(d);
    stages_[stage_index(Stage::DisplayResolve)].draws += collision_drawn.draws;
    if (draw_wires) {
        const Status wired = gizmo_wires_.record(list, frame_index_, view_proj, eye, wires_drawn);
        for (const Diagnostic& d : wired.diagnostics()) status.add(d);
        stages_[stage_index(Stage::DisplayResolve)].draws += wires_drawn.draws;
    }
    end(Stage::DisplayResolve);

    // ── Stage 11, blit: to the swapchain when there is a window, to the readback when there is
    //    not. Same frame graph either way, which is what makes a headless capture evidence about
    //    the frame the user sees rather than about a second code path. ─────────────────────────
    begin(Stage::Blit);
    UINT backbuffer_index = 0;
    if (sink == Sink::External) {
        const D3D12_RESOURCE_BARRIER to_shader =
            transition(external->texture, D3D12_RESOURCE_STATE_RENDER_TARGET,
                       D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        list->ResourceBarrier(1, &to_shader);
    } else if (sink == Sink::Present) {
        backbuffer_index = swapchain_->GetCurrentBackBufferIndex();
        Tracked& back = backbuffers_[backbuffer_index];
        display_target_.barrier(list, D3D12_RESOURCE_STATE_COPY_SOURCE);
        back.barrier(list, D3D12_RESOURCE_STATE_COPY_DEST);
        list->CopyResource(back.get(), display_target_.get());
        back.barrier(list, D3D12_RESOURCE_STATE_PRESENT);
    } else {
        display_target_.barrier(list, D3D12_RESOURCE_STATE_COPY_SOURCE);
        const UINT row_pitch = static_cast<UINT>((static_cast<UINT64>(width) * 4 + 255) & ~UINT64{255});
        D3D12_TEXTURE_COPY_LOCATION dst{};
        dst.pResource = readback_.get();
        dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dst.PlacedFootprint.Offset = 0;
        dst.PlacedFootprint.Footprint.Format = kDisplayFormat;
        dst.PlacedFootprint.Footprint.Width = width;
        dst.PlacedFootprint.Footprint.Height = height;
        dst.PlacedFootprint.Footprint.Depth = 1;
        dst.PlacedFootprint.Footprint.RowPitch = row_pitch;
        D3D12_TEXTURE_COPY_LOCATION src{};
        src.pResource = display_target_.get();
        src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        src.SubresourceIndex = 0;
        list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);

        // ★ THE RESOLVE'S INPUT, TAKEN AFTER THE RESOLVE HAS READ IT. Copying it here rather than
        //   before stage 10 keeps one command list and one submit, so the two images cannot be two
        //   different frames -- which is the whole basis of the per-pixel oracle.
        if (sink == Sink::ReadbackWithSource) {
            hdr_target_.barrier(list, D3D12_RESOURCE_STATE_COPY_SOURCE);
            const UINT hdr_pitch = static_cast<UINT>(
                (static_cast<UINT64>(width) * kHdrBytesPerPixel + 255) & ~UINT64{255});
            D3D12_TEXTURE_COPY_LOCATION hdr_dst{};
            hdr_dst.pResource = source_readback_.get();
            hdr_dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            hdr_dst.PlacedFootprint.Offset = 0;
            hdr_dst.PlacedFootprint.Footprint.Format = kHdrFormat;
            hdr_dst.PlacedFootprint.Footprint.Width = width;
            hdr_dst.PlacedFootprint.Footprint.Height = height;
            hdr_dst.PlacedFootprint.Footprint.Depth = 1;
            hdr_dst.PlacedFootprint.Footprint.RowPitch = hdr_pitch;
            D3D12_TEXTURE_COPY_LOCATION hdr_src{};
            hdr_src.pResource = hdr_target_.get();
            hdr_src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            hdr_src.SubresourceIndex = 0;
            list->CopyTextureRegion(&hdr_dst, 0, 0, 0, &hdr_src, nullptr);
        }
        if (draw_ids) {
            draw_id_target_.barrier(list, D3D12_RESOURCE_STATE_COPY_SOURCE);
            D3D12_TEXTURE_COPY_LOCATION id_dst{};
            id_dst.pResource = draw_id_readback_.get();
            id_dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            id_dst.PlacedFootprint.Footprint.Format = kDrawIdFormat;
            id_dst.PlacedFootprint.Footprint.Width = width;
            id_dst.PlacedFootprint.Footprint.Height = height;
            id_dst.PlacedFootprint.Footprint.Depth = 1;
            id_dst.PlacedFootprint.Footprint.RowPitch = static_cast<UINT>(draw_id_row_pitch(width));
            D3D12_TEXTURE_COPY_LOCATION id_src{};
            id_src.pResource = draw_id_target_.get();
            id_src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            id_src.SubresourceIndex = 0;
            list->CopyTextureRegion(&id_dst, 0, 0, 0, &id_src, nullptr);
        }
    }
    stages_[stage_index(Stage::Blit)].draws = 1;
    end(Stage::Blit);

    stamp(list, kFrameTotalEnd);
    list->ResolveQueryData(query_heap_.get(), D3D12_QUERY_TYPE_TIMESTAMP,
                           frame_index_ * kTimestampsPerFrame, kTimestampsPerFrame,
                           query_readback_.get(),
                           static_cast<UINT64>(frame_index_) * kTimestampsPerFrame * sizeof(u64));

    if (FAILED(list->Close())) {
        status.add(blocking("RND.FRAME.CLOSE", "the frame's command list failed to close."));
        return status;
    }
    const LifetimeMutant mutant = face != nullptr && (!lifetime_mutant_planted_ || lifetime_mutant() == LifetimeMutant::stale_descriptor)
                                      ? lifetime_mutant()
                                      : LifetimeMutant::none;
    if (mutant != LifetimeMutant::none && mutant != LifetimeMutant::stale_descriptor) {
        lifetime_mutant_planted_ = true;
        d3d12_close_test_gate();
    }
    if (mutant == LifetimeMutant::release_before_execute) source_readback_.resource.reset();   // the list copies the HDR face into it
    ID3D12CommandList* lists[] = {list};
    d3d12_trace_submit(queue_.get(), face != nullptr ? "frame cube-face" : "frame", fence_next_, width, height);
    const auto frame_submitted = std::chrono::steady_clock::now();
    queue_->ExecuteCommandLists(1, lists);

    slot.fence_value = fence_next_++;
    queue_->Signal(fence_.get(), slot.fence_value);
    last_frame_fence_ = slot.fence_value;
    if (mutant != LifetimeMutant::none) {
        if (mutant == LifetimeMutant::heap_in_flight) srv_heap_.reset();
        if (mutant == LifetimeMutant::release_in_flight) source_readback_.resource.reset();
        if (mutant == LifetimeMutant::allocator_reset) {
            const HRESULT hr = slot.allocator->Reset();
            std::fprintf(stderr, "probesafe mutant allocator_reset: Reset returned 0x%08lx\n", static_cast<unsigned long>(hr));
        }
        // The debug layer checks a list's references when the queue reaches it, and GPU-based validation posts
        // after the list retires: both need the gate open.
        u32 errors = report_lifetime_mutant(device_.get(), mutant, "reported once planted");
        d3d12_open_test_gate();
        const bool ran = wait_on(slot.fence_value, 10000);
        Sleep(500);
        errors += report_lifetime_mutant(device_.get(), mutant, ran ? "reported after the GPU ran the frame" : "reported; the frame did not finish in 10 s");
        end_lifetime_mutant_run(errors);
    }

    // Everything above this line is the renderer's own CPU work. Everything below it is either
    // blocking on the GPU or handing the frame to the compositor, and neither belongs in cpu_ms.
    const auto submitted = std::chrono::steady_clock::now();
    const double  wait_before_submit_ms = waited_ms;

    if (sink == Sink::Present) {
        const auto    present_started = std::chrono::steady_clock::now();
        const HRESULT hr = swapchain_->Present(1, 0);
        waited_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - present_started).count();
        if (FAILED(hr)) {
            status.add(hr_blocking("RND.FRAME.PRESENT", "Present", hr));
            Status removed = check_device_removed("Present");
            for (const Diagnostic& d : removed.diagnostics()) status.add(d);
            return status;
        }
    } else if (sink != Sink::External && !submitting_async_ && !wait_on(slot.fence_value, face != nullptr ? 10000 : 5000)) {
        // A readback must be complete before the caller reads it, so this frame is not pipelined.
        device_lost_ = true;
        status.add(blocking("RND.CAPTURE.TIMEOUT", "the graphics card did not finish a capture frame in time."));
        return status;
    }
    if (capture_frame) {
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - frame_submitted).count();
        stats_.last_submission_ms = ms;
        stats_.max_submission_ms = std::max(stats_.max_submission_ms, ms);
        ++stats_.timed_submissions;
    }

    frame_index_ = (frame_index_ + 1) % frames_in_flight_;
    ++stats_.frames;
    stats_.instances = instance_count;
    stats_.mesh_batches = static_cast<u32>(live_.mesh().batches.size());
    stats_.triangles = live_.mesh().triangles_drawn;
    stats_.lines = overlay_count / 2;
    stats_.textured_batches = drew_textured;
    stats_.flat_batches = drew_flat;
    stats_.missing_batches = drew_missing;
    stats_.texture_binds = texture_binds;
    stats_.canvas_pass_rows = static_cast<u32>(canvas_rows);
    stats_.canvas_pass_rows_dropped = canvas_rows_dropped;
    stats_.outline_draws = outline_draws;
    stats_.hatch_draws = hatch_draws;
    stats_.hidden_hatch_draws = hidden_hatch_draws;
    stats_.gizmo_wire_draws = wires_drawn.draws;
    stats_.volume_light_draws = volume_light_draws;
    stats_.volume_lights = volume_light_draws > 0 ? volume_lights_.volume_count() : 0;
    stats_.gizmo_wire_vertices = wires_drawn.vertices;
    stats_.collision_draws = collision_drawn.draws;
    stats_.collision_vertices = collision_drawn.vertices;
    stats_.blended_draws = blended_draws;
    stats_.blend_pso_failures = blend_pso_failures_;
    stats_.pipeline_failures = pipeline_failures_;
    stats_.stand_in_frame = frame_stand_in_;
    stats_.textures_resident = static_cast<u32>(textures_.size());
    stats_.texture_bytes = texture_bytes_;
    stats_.draws = 0;
    for (const StageInfo& stage : stages_) stats_.draws += stage.draws;
    const double to_submit = std::chrono::duration<double, std::milli>(submitted - cpu_started).count();
    stats_.wait_ms = static_cast<f32>(waited_ms);
    stats_.cpu_ms = static_cast<f32>(std::max(to_submit - wait_before_submit_ms, 0.0));

    drain_validation();
    Status removed = check_device_removed("end of frame");
    for (const Diagnostic& d : removed.diagnostics()) status.add(d);
    return status;
}

// Reads back the timestamps this SLOT wrote the last time it was used — which the caller has just
// finished fencing on, so the data is complete. Per-stage GPU cost therefore lags by
// `frames_in_flight` frames; that is the price of never stalling the pipeline to read a counter.
void Preview::read_previous_timestamps() {
    if (!query_readback_) return;
    const std::size_t offset = static_cast<std::size_t>(frame_index_) * kTimestampsPerFrame;
    D3D12_RANGE       range{offset * sizeof(u64), (offset + kTimestampsPerFrame) * sizeof(u64)};
    void*             raw = nullptr;
    if (FAILED(query_readback_.resource->Map(0, &range, &raw))) return;
    const u64* ticks = static_cast<const u64*>(raw);
    const auto to_ms = [&](u64 begin_tick, u64 end_tick) {
        if (end_tick <= begin_tick) return 0.f;
        return static_cast<f32>(static_cast<double>(end_tick - begin_tick) * 1000.0
                                / static_cast<double>(timestamp_frequency_));
    };
    for (u32 i = 0; i < kStageCount; ++i) {
        stages_[i].gpu_ms = to_ms(ticks[offset + i * 2], ticks[offset + i * 2 + 1]);
    }
    stats_.gpu_ms = to_ms(ticks[offset + kFrameTotalBegin], ticks[offset + kFrameTotalEnd]);
    D3D12_RANGE nothing{0, 0};
    query_readback_.resource->Unmap(0, &nothing);
}

Status Preview::render_and_present(const FlyCamera& cam) {
    Status status;
    if (!swapchain_) {
        status.add(blocking("RND.PRESENT.NOWINDOW",
                            "render_and_present was called with no window attached; use capture() "
                            "for the headless path."));
        return status;
    }
    return render_frame(cam, window_width_, window_height_, Sink::Present);
}

Status Preview::render_to(const RenderTargetView& view, const FlyCamera& cam) {
    Status status;
    if (view.texture == nullptr || view.width == 0 || view.height == 0) {
        status.add(blocking("RND.RENDERTO.VIEW", "render_to was given no texture or a zero size."));
        return status;
    }
    const D3D12_RESOURCE_DESC desc = view.texture->GetDesc();
    if (desc.Format != kViewportTextureFormat && desc.Format != DXGI_FORMAT_R8G8B8A8_TYPELESS) {
        status.add(blocking("RND.RENDERTO.FORMAT",
                            "the viewport texture must be R8G8B8A8_UNORM (or TYPELESS) with an "
                            "R8G8B8A8_UNORM_SRGB render-target view."));
        return status;
    }
    return render_frame(cam, view.width, view.height, Sink::External, &view);
}

Result<CapturedFrame> Preview::capture(const FlyCamera& cam, u32 width, u32 height, const CaptureOptions& options) {
    width = std::max(width, 1u);
    height = std::max(height, 1u);

    if (options.ball) {
        const Status ready = prepare_ball(*options.ball);
        if (!ready.ok()) {
            Result<CapturedFrame> failed;
            for (const Diagnostic& d : ready.diagnostics()) failed.add(d);
            return failed;
        }
    }
    draw_ids_wanted_ = options.draw_ids;
    set_highlight(options.highlight);
    const Status rendered = render_frame(cam, width, height, Sink::Readback, nullptr, options.selection_outline && !options.ball);
    draw_ids_wanted_ = false;
    highlight_placements_.clear();
    finish_ball();
    if (!rendered.ok()) {
        Result<CapturedFrame> failed;
        for (const Diagnostic& d : rendered.diagnostics()) failed.add(d);
        return failed;
    }

    Result<CapturedFrame> result = read_capture(width, height, options.draw_ids);
    for (const Diagnostic& d : rendered.diagnostics()) result.add(d);
    return result;
}

Result<CapturedFrame> Preview::read_capture(u32 width, u32 height, bool draw_ids) {
    const UINT64 row_pitch = (static_cast<UINT64>(width) * 4 + 255) & ~UINT64{255};
    void*        raw = nullptr;
    D3D12_RANGE  range{0, static_cast<SIZE_T>(row_pitch) * height};
    if (FAILED(readback_.resource->Map(0, &range, &raw))) {
        Result<CapturedFrame> failed;
        failed.add(blocking("RND.CAPTURE.MAP", "the capture readback buffer could not be mapped."));
        return failed;
    }
    const u8*     mapped = static_cast<const u8*>(raw);
    CapturedFrame frame;
    frame.width = width;
    frame.height = height;
    if (draw_ids) frame.colour_shaders = colour_shaders_;
    frame.rgba.resize(static_cast<std::size_t>(width) * height * 4);
    for (u32 y = 0; y < height; ++y) {
        std::memcpy(frame.rgba.data() + static_cast<std::size_t>(y) * width * 4,
                    mapped + static_cast<std::size_t>(y) * row_pitch,
                    static_cast<std::size_t>(width) * 4);
    }
    D3D12_RANGE nothing{0, 0};
    readback_.resource->Unmap(0, &nothing);

    if (draw_ids) {
        const UINT64 id_pitch = draw_id_row_pitch(width);
        const D3D12_RANGE id_range{0, static_cast<SIZE_T>(id_pitch) * height};
        if (FAILED(draw_id_readback_.resource->Map(0, &id_range, &raw))) {
            Result<CapturedFrame> failed;
            failed.add(blocking("RND.CAPTURE.IDMAP", "the draw-id readback buffer could not be mapped."));
            return failed;
        }
        const std::size_t pixels = static_cast<std::size_t>(width) * height;
        frame.draw_ids.resize(pixels);
        frame.translucent_draw_ids.resize(pixels);
        for (u32 y = 0; y < height; ++y) {
            const u32* row = reinterpret_cast<const u32*>(static_cast<const u8*>(raw) + y * id_pitch);
            const std::size_t first = static_cast<std::size_t>(y) * width;
            for (u32 x = 0; x < width; ++x) {
                frame.draw_ids[first + x] = row[2 * x];
                frame.translucent_draw_ids[first + x] = row[2 * x + 1];
            }
        }
        draw_id_readback_.resource->Unmap(0, &nothing);
    }

    return Result<CapturedFrame>(std::move(frame));
}


Status Preview::prepare_ball(const BallPlacement& ball) {
    Status status;
    const MeshScene& mesh = live_.mesh();
    // The ball is a mover: it takes the binding a moving placement of the material draws with (its shaderset
    // element, so the volume-lit program family), and a static's only when nothing moving uses the material.
    const std::vector<SceneClass>& classes = live_.scene().classes;
    const auto moves = [&](const MeshBatch& b) {
        return b.first_instance < mesh.instances.size() && mesh.instances[b.first_instance].klass < classes.size()
               && classes[mesh.instances[b.first_instance].klass].kind == ClassKind::DynamicMeshAsset;
    };
    std::size_t source = kNoBallBatch;
    for (std::size_t i = 0; i < mesh.batches.size(); ++i) {
        const MeshBatch& b = mesh.batches[i];
        if (b.material != ball.material || b.environment || b.instance_count == 0) continue;
        if (source == kNoBallBatch) source = i;
        if (moves(b)) {
            source = i;
            break;
        }
    }
    if (source == kNoBallBatch) {
        status.add(blocking(kBallUndrawn, "Nothing in the map uses this material yet. Put it on something to see it here."));
        return status;
    }
    if (ball.sphere.vertices.empty() || ball.sphere.indices.empty()) {
        status.add(blocking("RND.BALL.EMPTY", "the ball has no geometry."));
        return status;
    }
    const UINT64 completed = fence_->GetCompletedValue();
    std::size_t  slot = ball_buffers_.size();
    for (std::size_t k = 0; k < ball_buffers_.size(); ++k) {
        if (completed >= ball_buffers_[k].fence) {
            slot = k;
            break;
        }
    }
    if (slot == ball_buffers_.size()) {
        status.add(blocking("RND.CAPTURE.BUSY", "both ball buffers are still being read by the GPU; collect a capture first."));
        return status;
    }
    BallBuffer&  target = ball_buffers_[slot];
    const UINT64 vertex_bytes = ball.sphere.vertices.size() * sizeof(MeshVertexPNT);
    const UINT64 index_bytes = ball.sphere.indices.size() * sizeof(u32);
    const UINT64 instance_offset = (vertex_bytes + index_bytes + 255) & ~UINT64{255};
    const UINT64 total = instance_offset + sizeof(GpuInstance);
    if (!target.buffer || target.capacity < total) {
        target.buffer = {};
        target.capacity = 0;
        if (FAILED(create_committed(device_.get(), D3D12_HEAP_TYPE_UPLOAD, buffer_desc(total, D3D12_RESOURCE_FLAG_NONE),
                                    D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, target.buffer))) {
            status.add(blocking("RND.BALL.ALLOC", "the ball's buffer could not be allocated."));
            return status;
        }
        target.capacity = total;
    }
    u8*         mapped = nullptr;
    D3D12_RANGE no_read{0, 0};
    if (FAILED(target.buffer.resource->Map(0, &no_read, reinterpret_cast<void**>(&mapped)))) {
        status.add(blocking("RND.BALL.MAP", "the ball's buffer could not be mapped."));
        return status;
    }
    std::memcpy(mapped, ball.sphere.vertices.data(), vertex_bytes);
    std::memcpy(mapped + vertex_bytes, ball.sphere.indices.data(), index_bytes);
    GpuInstance instance{};
    instance.world[0] = instance.world[5] = instance.world[10] = 1.f;
    instance.world[3] = ball.light_at.x;
    instance.world[7] = ball.light_at.y;
    instance.world[11] = ball.light_at.z;
    instance.rgba = 0xFFFFFFFFu;
    instance.flags = kInstanceVisible | kInstanceModelRow | kInstanceBall;
    const MeshBatch& from = mesh.batches[source];
    instance.klass = from.first_instance < mesh.instances.size() ? mesh.instances[from.first_instance].klass : 0u;
    instance.pad = ~0u;   // no placement: every per-placement table misses and the ball_* words stand in
    std::memcpy(mapped + instance_offset, &instance, sizeof instance);
    target.buffer.resource->Unmap(0, nullptr);

    const D3D12_GPU_VIRTUAL_ADDRESS va = target.buffer.get()->GetGPUVirtualAddress();
    ball_vbv_ = {va, static_cast<UINT>(vertex_bytes), static_cast<UINT>(sizeof(MeshVertexPNT))};
    ball_ibv_ = {va + vertex_bytes, static_cast<UINT>(index_bytes), DXGI_FORMAT_R32_UINT};
    ball_instance_va_ = va + instance_offset;
    ball_index_count_ = static_cast<u32>(ball.sphere.indices.size());
    ball_at_ = ball.light_at;
    ball_neutral_ = ball.neutral_light;
    ball_slot_ = slot;
    ball_batch_ = source;
    return status;
}

void Preview::finish_ball() {
    if (ball_batch_ == kNoBallBatch) return;
    ball_buffers_[ball_slot_].fence = last_frame_fence_;
    if (!g_mutant_ball_kept) ball_batch_ = kNoBallBatch;
}

bool Preview::shading_ready() const { return !device_lost_ && !bindings_refused_ && pipelines_ && pipelines_->idle(); }

// The refusals submit_capture and prepare_ball answer with RND.CAPTURE.BUSY or kCaptureNotResident.
bool Preview::ball_capture_free() const {
    if (async_capture_ || staged_probes_ || staged_gi_) return false;
    const UINT64 completed = fence_->GetCompletedValue();
    return completed >= capture_targets_.fence
           && std::ranges::any_of(ball_buffers_, [&](const BallBuffer& b) { return completed >= b.fence; });
}

Result<CaptureTicket> Preview::submit_capture(const FlyCamera& cam, u32 width, u32 height, const CaptureOptions& options) {
    if (async_capture_ || fence_->GetCompletedValue() < capture_targets_.fence) {
        return Result<CaptureTicket>(std::vector{blocking("RND.CAPTURE.BUSY", "a non-blocking capture is already in flight; collect it first.")});
    }
    if (options.draw_ids) {
        return Result<CaptureTicket>(std::vector{blocking("RND.CAPTURE.IDS", "a non-blocking capture does not read draw ids; use capture().")});
    }
    // Uploading a staged probe set or GI layer here would block the frame (MCP_DESIGN 16.1); the caller retries.
    if (staged_probes_ || staged_gi_) {
        return Result<CaptureTicket>(std::vector{blocking(kCaptureNotResident, "baked lighting is still uploading; the capture waits for it.")});
    }
    width = std::max(width, 1u);
    height = std::max(height, 1u);
    if (options.ball) {
        const Status ready = prepare_ball(*options.ball);
        if (!ready.ok()) {
            Result<CaptureTicket> failed;
            for (const Diagnostic& d : ready.diagnostics()) failed.add(d);
            return failed;
        }
    }
    if (!g_mutant_capture_shares_targets) swap_capture_targets();
    submitting_async_ = true;
    if (options.ball) {
        picture_textures_ = textures_worn_by({&ball_batch_, 1});
    } else if (options.picture_of) {
        std::vector<std::size_t> batches;
        for (const u32 placement : live_.placements_of(live_.actor_index(*options.picture_of)))
            for (const MeshBatch& batch : live_.group_batches(placement)) batches.push_back(static_cast<std::size_t>(&batch - live_.mesh().batches.data()));
        picture_textures_ = textures_worn_by(batches);
    }
    set_highlight(options.highlight);
    const Status rendered = render_frame(cam, width, height, Sink::Readback, nullptr, options.selection_outline && !options.ball);
    submitting_async_ = false;
    picture_textures_.reset();
    highlight_placements_.clear();
    finish_ball();
    if (capture_targets_active_) swap_capture_targets();
    capture_targets_.fence = last_frame_fence_;
    if (!rendered.ok()) {
        Result<CaptureTicket> failed;
        for (const Diagnostic& d : rendered.diagnostics()) failed.add(d);
        return failed;
    }
    async_capture_ = AsyncCapture{last_frame_fence_, ++async_serial_, width, height, false};
    return CaptureTicket{last_frame_fence_, async_serial_};
}

std::optional<Result<CapturedFrame>> Preview::try_collect(CaptureTicket ticket) {
    if (!async_capture_ || async_capture_->serial != ticket.slot) {
        // A ticket nobody will collect (its service stopped) must not hold the slot; the set's fence still guards reuse.
        async_capture_.reset();
        return Result<CapturedFrame>(std::vector{blocking("RND.CAPTURE.TICKET", "no capture is in flight under this ticket.")});
    }
    if (device_lost_) {
        async_capture_.reset();
        return Result<CapturedFrame>(std::vector{blocking("RND.CAPTURE.LOST", "the device was lost before this capture was collected.")});
    }
    if (fence_->GetCompletedValue() < async_capture_->fence) return std::nullopt;
    const AsyncCapture done = *async_capture_;
    async_capture_.reset();
    if (!g_mutant_capture_shares_targets) swap_capture_targets();
    Result<CapturedFrame> frame = read_capture(done.width, done.height, false);
    if (capture_targets_active_) swap_capture_targets();
    return frame;
}

Result<CapturedHdrFrame> Preview::capture_with_source(const FlyCamera& cam, u32 width, u32 height) {
    width = std::max(width, 1u);
    height = std::max(height, 1u);

    Result<CapturedHdrFrame> failed;
    const Status rendered = render_frame(cam, width, height, Sink::ReadbackWithSource);
    if (!rendered.ok()) {
        for (const Diagnostic& d : rendered.diagnostics()) failed.add(d);
        return failed;
    }

    CapturedHdrFrame frame;
    frame.width = width;
    frame.height = height;

    const UINT64 rgba_pitch = (static_cast<UINT64>(width) * 4 + 255) & ~UINT64{255};
    void*        raw = nullptr;
    D3D12_RANGE  rgba_range{0, static_cast<SIZE_T>(rgba_pitch) * height};
    if (FAILED(readback_.resource->Map(0, &rgba_range, &raw))) {
        failed.add(blocking("RND.CAPTURE.MAP", "the capture readback buffer could not be mapped."));
        return failed;
    }
    const u8* mapped = static_cast<const u8*>(raw);
    frame.rgba.resize(static_cast<std::size_t>(width) * height * 4);
    for (u32 y = 0; y < height; ++y) {
        std::memcpy(frame.rgba.data() + static_cast<std::size_t>(y) * width * 4,
                    mapped + static_cast<std::size_t>(y) * rgba_pitch,
                    static_cast<std::size_t>(width) * 4);
    }
    D3D12_RANGE nothing{0, 0};
    readback_.resource->Unmap(0, &nothing);

    const UINT64 hdr_pitch = (static_cast<UINT64>(width) * kHdrBytesPerPixel + 255) & ~UINT64{255};
    D3D12_RANGE  hdr_range{0, static_cast<SIZE_T>(hdr_pitch) * height};
    if (FAILED(source_readback_.resource->Map(0, &hdr_range, &raw))) {
        failed.add(blocking("RND.CAPTURE.SRCMAP",
                            "the tonemap-source readback buffer could not be mapped."));
        return failed;
    }
    const u8* hdr_mapped = static_cast<const u8*>(raw);
    frame.hdr.resize(static_cast<std::size_t>(width) * height * 4);
    for (u32 y = 0; y < height; ++y) {
        const u8* row = hdr_mapped + static_cast<std::size_t>(y) * hdr_pitch;
        f32*      out = frame.hdr.data() + static_cast<std::size_t>(y) * width * 4;
        for (u32 x = 0; x < width * 4; ++x) {
            u16 h = 0;
            std::memcpy(&h, row + static_cast<std::size_t>(x) * 2, sizeof h);
            out[x] = half_to_float(h);
        }
    }
    source_readback_.resource->Unmap(0, &nothing);

    Result<CapturedHdrFrame> result(std::move(frame));
    for (const Diagnostic& d : rendered.diagnostics()) result.add(d);
    return result;
}

Result<HdrFace> Preview::render_hdr_face(const FaceView& face, u32 size) {
    Result<HdrFace> failed;
    const Status    rendered = render_frame(FlyCamera{}, size, size, Sink::ReadbackWithSource, nullptr, false, &face);
    if (!rendered.ok()) {
        for (const Diagnostic& d : rendered.diagnostics()) failed.add(d);
        return failed;
    }
    if (face.mode == CaptureMode::Probe && face.content.post) return display_face(size);
    const std::size_t row_bytes = static_cast<std::size_t>(size) * kHdrBytesPerPixel;
    const UINT64      pitch = (row_bytes + 255) & ~UINT64{255};
    void*             raw = nullptr;
    D3D12_RANGE       range{0, static_cast<SIZE_T>(pitch) * size};
    if (FAILED(source_readback_.resource->Map(0, &range, &raw))) {
        failed.add(blocking("RND.CAPTURE.SRCMAP", "the tonemap-source readback buffer could not be mapped."));
        return failed;
    }
    HdrFace out;
    out.texels.resize(static_cast<std::size_t>(size) * size * 4);
    for (u32 y = 0; y < size; ++y) {
        std::memcpy(out.texels.data() + static_cast<std::size_t>(y) * size * 4,
                    static_cast<const u8*>(raw) + static_cast<std::size_t>(y) * pitch, row_bytes);
    }
    D3D12_RANGE nothing{0, 0};
    source_readback_.resource->Unmap(0, &nothing);
    return Result<HdrFace>(std::move(out));
}

// The frame the viewport shows (bloom, exposure, tone curve, sRGB encode), decoded back to linear.
Result<HdrFace> Preview::display_face(u32 size) {
    static const std::array<u16, 256> kLinearOfSrgb = [] {
        std::array<u16, 256> table{};
        for (u32 i = 0; i < 256; ++i) {
            const f32 c = static_cast<f32>(i) / 255.f;
            table[i] = codecs::float_to_half(c <= 0.04045f ? c / 12.92f : std::pow((c + 0.055f) / 1.055f, 2.4f));
        }
        return table;
    }();
    Result<HdrFace> failed;
    const UINT64    pitch = (static_cast<UINT64>(size) * 4 + 255) & ~UINT64{255};
    void*           raw = nullptr;
    D3D12_RANGE     range{0, static_cast<SIZE_T>(pitch) * size};
    if (FAILED(readback_.resource->Map(0, &range, &raw))) {
        failed.add(blocking("RND.CAPTURE.MAP", "the capture readback buffer could not be mapped."));
        return failed;
    }
    HdrFace out;
    out.texels.resize(static_cast<std::size_t>(size) * size * 4);
    for (u32 y = 0; y < size; ++y) {
        const u8* row = static_cast<const u8*>(raw) + static_cast<std::size_t>(y) * pitch;
        u16*      texel = out.texels.data() + static_cast<std::size_t>(y) * size * 4;
        for (u32 x = 0; x < size; ++x, row += 4, texel += 4) {
            for (u32 c = 0; c < 3; ++c) texel[c] = kLinearOfSrgb[row[c]];
            texel[3] = codecs::float_to_half(static_cast<f32>(row[3]) / 255.f);
        }
    }
    D3D12_RANGE nothing{0, 0};
    readback_.resource->Unmap(0, &nothing);
    return Result<HdrFace>(std::move(out));
}

Status Preview::render(const RenderScene& render_scene, const Camera& camera, RenderTarget& target) {
    Status status;
    if (render_scene.doc == nullptr) {
        status.add(blocking("RND.RENDER.NODOC", "RenderScene::doc is null; there is nothing to draw."));
        return status;
    }
    // `RenderScene::baked` and `RenderScene::ctx` are carried by the contract for the stages that
    // are still EMPTY: the bake store feeds forward-opaque's GI term and PreviewContext::sim_time
    // pins mover and particle phase (`05` §4.2). Nothing filled reads them yet, and inventing a use
    // now would be worse than leaving the seam visible.
    if (render_scene.doc != last_document_) {
        last_document_ = render_scene.doc;
        Status scene_status = set_scene(build_scene(*render_scene.doc, ++contract_revision_));
        for (const Diagnostic& d : scene_status.diagnostics()) status.add(d);
        if (!scene_status.ok()) return status;
    }
    Result<CapturedFrame> frame = capture(from_camera(camera), target.width, target.height, CaptureOptions{});
    for (const Diagnostic& d : frame.diagnostics()) status.add(d);
    return status;
}

FrameStats Preview::last_frame_stats() const {
    FrameStats out;
    out.cpu_ms = stats_.cpu_ms;
    out.gpu_ms = stats_.gpu_ms;
    out.draws = stats_.draws;
    return out;
}

}  // namespace

namespace echo::render {

Result<PreviewPtr> PreviewRenderer::create(const PreviewOptions& options) {
    Result<PreviewPtr> result;
    PreviewPtr         preview(new Preview());   // a failed init still goes through the deleter's drain
    const Status       status = static_cast<Preview&>(*preview).init(options);
    for (const Diagnostic& d : status.diagnostics()) result.add(d);
    if (!status.ok()) return result;
    return Result<PreviewPtr>(std::move(preview));
}

bool add_preview_extension(PreviewRenderer& renderer, std::unique_ptr<PreviewExtension> pass, bool game_ui) {
    auto* preview = dynamic_cast<Preview*>(&renderer);
    return preview != nullptr && preview->add_extension(std::move(pass), game_ui) != nullptr;
}

void PreviewRendererDelete::operator()(PreviewRenderer* renderer) const {
    if (renderer == nullptr) return;
    echo::gpusafe::GpuParking& parking = echo::gpusafe::GpuParking::instance();
    parking.reap();
    auto* preview = dynamic_cast<Preview*>(renderer);
    if (preview == nullptr || preview->drain_for_release()) {
        delete renderer;
        return;
    }
    parking.park("a preview's queue", preview->release_progress(), 1,
                 std::shared_ptr<void>(renderer, [](PreviewRenderer* parked) { delete parked; }));
}

Status rebuild_preview_device(PreviewRenderer& renderer, const PreviewOptions& options) {
    auto* preview = dynamic_cast<Preview*>(&renderer);
    if (preview == nullptr) return Status({blocking("RND.DEVICE.REMOVED", "this renderer cannot rebuild its device in place.")});
    // A removed device completes every fence, so this waits only on a device that still runs.
    if (!preview->drain_for_release()) {
        return Status({blocking("RND.DEVICE.REMOVED", "the graphics card still runs the view's last work, so its objects cannot be freed yet.")});
    }
    preview->~Preview();
    ::new (static_cast<void*>(preview)) Preview();
    return preview->init(options);
}

}  // namespace echo::render
