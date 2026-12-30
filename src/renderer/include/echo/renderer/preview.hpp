// NOTICE: parts of this file are adapted from, or describe, Echo VR's shaders, solely for interoperability (an
// accurate material preview). They are not original EchoConstruct work and this file is excluded from
// EchoConstruct's MIT licence. All rights belong to their respective owners (Echo VR's developer and publisher); no
// ownership is claimed, EchoConstruct is not affiliated with or endorsed by them, and the adapted parts will be
// removed on a rights holder's request. See NOTICE and LICENSE.
#pragma once

// The preview renderer's public face. It names no graphics API and no windowing API: a window
// arrives as an opaque handle and never as an HWND, and every D3D12 type stays inside
// preview_d3d12.cpp. That is not tidiness — `05` §8 and `14` §7 require the renderer to be
// HEADLESS-CONSTRUCTIBLE, because the fidelity harness and CI have no window to give it, and
// `capture()` is the path both of them take.

#include <array>
#include <atomic>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <echo/renderer/bake.hpp>
#include <echo/renderer/camera.hpp>
#include <echo/renderer/canvas_layout.hpp>
#include <echo/document-model/scene_delta.hpp>
#include <echo/renderer/frame_graph.hpp>
#include <echo/renderer/lightmap_scene.hpp>
#include <echo/renderer/live_scene.hpp>
#include <echo/renderer/look_constants.hpp>
#include <echo/renderer/material_scene.hpp>
#include <echo/renderer/mesh_scene.hpp>
#include <echo/renderer/scene.hpp>

struct ID3D12Device;
struct ID3D12CommandQueue;

namespace echo::codecs {
struct VolumetricLight;
}

namespace echo::render {

struct RenderTargetView;   // render_target_view.hpp, the only header here that names D3D12

struct PreviewStats {
    // ★ CPU TIME IS THE RENDERER'S OWN WORK, WITH EVERY BLOCKING WAIT SUBTRACTED. Measuring wall
    //   time around the whole call would report the GPU's cost as the CPU's — and on the capture
    //   path, where the frame is deliberately not pipelined, the readback stall would dominate the
    //   number and the budget would be measuring the wrong thing entirely.
    f32 cpu_ms{};          // building and submitting the frame; excludes all waiting
    f32 wait_ms{};         // blocked on a frame in flight, or on a readback fence
    f32 gpu_ms{};          // measured by timestamp queries, not inferred from the clock
    u32 draws{};
    u32 instances{};
    u32 mesh_batches{};
    u64 triangles{};
    u32 lines{};
    u64 frames{};
    u32 device_resets{};   // ★ published: a silent device reset is a perf mystery later
    // ★ THE D3D12 DEBUG LAYER'S OWN VERDICT, COUNTED RATHER THAN HOPED FOR, and only when
    //   PreviewOptions::debug_layer asked for it. `validation_messages` is every message the layer
    //   emitted and exists so a zero in `validation_errors` is proof the queue was live rather than
    //   proof it was never attached.
    u32 validation_messages{};
    u32 validation_errors{};
    // ── What the forward pass drew with, per frame ──────────────────────────────────────────────
    u32 textured_batches{};
    u32 flat_batches{};
    u32 missing_batches{};   // ★ a batch whose material NAMED a base colour that would not load
    u32 texture_binds{};     // descriptor-table changes in the forward pass -- the state-change cost
    u32 canvas_pass_rows{};          // pass rows with a canvas RT in place of a receiver texture
    u32 canvas_pass_rows_dropped{};  // such rows past the spare rows, drawn with their own texture
    u32 outline_draws{};     // selection-outline draws in the last frame
    u32 hatch_draws{};       // stale-lighting hatch draws in the last frame
    u32 hidden_hatch_draws{};   // batches hatched as hidden in game (kViewHiddenInGame)
    u32 gizmo_wire_draws{};     // UI_GIZMOS G3: wire-pass draws in the last frame (0 when nothing drew)
    u32 gizmo_wire_vertices{};  // vertices those draws submitted, both passes
    u32 collision_draws{};      // COLLVIS: collision-view draws in the last frame (0 when it is off)
    u32 collision_vertices{};   // vertices those draws submitted
    u32 volume_light_draws{};   // VOLLIGHT3: light-shaft draws in the last frame, one per variant
    u32 volume_lights{};        // the volumes each of those draws instanced
    u32 blended_draws{};     // per-instance draws of blended batches (transparent types, blending modes)
    u32 blend_pso_failures{};   // blend-mode pipeline states the device refused; those batches are not drawn
    u32 pipeline_failures{};    // full forward pipeline states the device refused; their stand-ins keep drawing
    bool stand_in_frame{};      // the last frame drew with stand-in shading while the full pipelines compiled
    // ── Which path edits took, cumulative since create(). An edit that shows up in the first four
    //    took the level-load path; the edit path moves only the last four. ──────────────────────
    u64 scene_rebuilds{};        // set_scene
    u64 mesh_rebuilds{};         // set_mesh_scene: decoded geometry uploaded whole
    u64 material_rebuilds{};     // set_material_scene
    u64 gpu_idle_waits{};        // queue drains (wait_for_gpu)
    u64 structural_rebuilds{};   // build_scene re-runs from apply_deltas; no decode, no drain
    u64 transform_updates{};     // actors whose world matrix an edit re-derived
    u64 slots_uploaded{};        // instance slots copied through the per-frame upload ring
    u64 upload_bytes{};          // instance bytes copied through it
    u64 library_extensions{};    // apply_deltas calls that decoded and appended new assets
    u64 assets_appended{};       // mesh assets appended that way; the level's library is untouched
    u64 textures_appended{};     // base-colour textures uploaded for them
    u64 material_patches{};      // batches re-resolved in place because their material's or a map's bytes changed
    u64 model_replacements{};    // Document-derived models decoded in place for their placements: added, edited or reset
    u32 textures_resident{}; // distinct textures on the GPU
    u64 texture_bytes{};     // and what they occupy
    u64 texture_texel_bytes{};   // the texel bytes of the levels resident now, the unit the residency rule predicts in
    u64 texture_stream_reads{};  // packfile bytes the streamer has read
    u64 texture_mip_raises{};    // textures given more levels by streaming
    u64 texture_mip_drops{};     // and fewer, once the rule stopped asking for them
    u64 texture_stream_failures{};
    u64 srv_heap_rebuilds{};     // shader-visible heaps replaced (texture streaming, library growth)
    u64 stream_frames{};         // frames that ran texture streaming; a frozen capture runs none
    u64 depth_alpha_draws{};     // depth-prepass draws bound to the alpha-test-only pipeline (ps_depth_clip)
    double cube_face_ms[6]{};    // the last capture_cube's faces: render_frame's wall time less its pipeline wait
    // A capture frame (read back, or rendered while residency is not streaming) is one submission, waited for:
    // its submit-to-fence time is what the Windows GPU watchdog (TDR, ~2 s) would see.
    double max_submission_ms{};  // the slowest since the preview opened
    u64    timed_submissions{};
    double last_submission_ms{};
    u64    target_drains{};   // GPU drains taken to resize the viewport's or a sync capture's targets
};

struct PreviewOptions {
    bool debug_layer{false};
    u32  frames_in_flight{2};   // `05` §8: double-buffered, bounded fence waits
    std::array<f32, 4> clear_colour{0.f, 0.f, 0.f, 1.f};   // linear; what shows where nothing is drawn
    bool warp{false};           // W6-RENDER: the device goes on the WARP software adapter (after two failed rebuilds)
};

// Where apply_deltas decodes an asset the open level did not load: the same providers the level
// was built from. Non-owning; the caller keeps them alive while the level is open.
struct AssetSources {
    MeshSources     mesh;
    MaterialSources materials;
};

// How a Content thumbnail is lit: Off draws the frame the viewport would (level lighting, shader programs),
// the others draw every surface's base colour and emissive under a fixed light, independent of the level.
// WorkLight is TopSun at a brightness to build in, for a map whose lighting was never finished.
enum class ThumbnailLighting : u8 { Off, Fullbright, TopSun, WorkLight };

// View > Debug. Wireframe: triangle edges in the surface's own colour. Unlit: the surface's own colour, no lighting.
// Normals: the world normal as a colour. Overdraw: every layer adds one step of brightness, hidden ones too.
enum class DebugView : u8 { Off, Wireframe, Unlit, Normals, Overdraw };
enum class DebugPipeline : u8 { Own, Wireframe, Additive };
// scene.hlsl GAME_VIEW_DEBUG_*: bits of the frame's game_view word.
inline constexpr u32 kDebugUnlitBit = 512, kDebugNormalsBit = 1024, kDebugOverdrawBit = 2048;
struct DebugViewPlan {
    u32           frame_bits{};
    DebugPipeline pipeline{DebugPipeline::Own};   // the pipeline state every colour draw of the frame uses
    friend bool   operator==(const DebugViewPlan&, const DebugViewPlan&) = default;
};
inline bool g_mutant_debug_wireframe_is_off = false;   // must-fail arm: Wireframe draws as Off does
inline DebugViewPlan debug_view_plan(DebugView view) noexcept {
    switch (view) {
        case DebugView::Off: break;
        case DebugView::Wireframe: return g_mutant_debug_wireframe_is_off ? DebugViewPlan{} : DebugViewPlan{kDebugUnlitBit, DebugPipeline::Wireframe};
        case DebugView::Unlit: return {kDebugUnlitBit, DebugPipeline::Own};
        case DebugView::Normals: return {kDebugNormalsBit, DebugPipeline::Own};
        case DebugView::Overdraw: return {kDebugOverdrawBit, DebugPipeline::Additive};
    }
    return {};
}

// The material ball (MATERIALS_DESIGN 5.5): a sphere drawn with `material` on the movable route (no lightmap row,
// volume-lit under the probe-lit light mask, the level's reflection probe and k_world_ambient_spec), centred on
// `light_at`. Probe and volume are chosen by the game's instance rule at `light_at` (nearest probe point,
// select_volume), so the caller passes the target instance's position. The capture draws the sphere ONLY.
struct BallPlacement {
    MeshScene sphere;      // model space, centred on the origin: vertices and indices are read, batches ignored
    u64       material{};  // a material some placement in the level draws; the ball binds it from that batch
    Vec3      light_at{};
    bool      neutral_light{};   // no probe and no volume: the same light wherever the material is used
};
inline constexpr const char* kBallUndrawn = "RND.BALL.UNDRAWN";
// Must-fail arm of material_ball_tests: the ball capture drops its reflection probe.
inline bool g_mutant_ball_no_probe_reflection = false;
inline bool g_mutant_ball_draws_scene = false;   // the level draws around the sphere
inline bool g_mutant_ball_kept = false;          // the ball outlives its capture

struct CaptureOptions {
    bool selection_outline{true};   // false: the frame as if nothing were selected (thumbnails, PF1)
    bool draw_ids{false};            // also read back which draw wrote each pixel (CapturedFrame::draw_ids)
    std::vector<ActorId> highlight;  // outlined as the selection is, in its place (agent renders)
    std::optional<BallPlacement> ball;   // set: this capture draws the ball and nothing else
    // Set: a small picture of this object. As for a ball, only the textures it wears are read for the picture, and the
    // rest of the map keeps the levels the viewport has.
    std::optional<ActorId> picture_of;
};

// A native window handle, carried opaquely so this header stays toolkit-free.
struct NativeWindow {
    void* handle{};
};

// An image the caller owns: tightly packed RGBA8, `width * height * 4` bytes, top row first.
// ★ FULL FRAME. There is no sub-rectangle parameter and there will not be one: a cropped render
//   capture is a narrow metric, and narrow metrics have already lied on this project.
enum class ColourShader : u8 { NotDrawn, Generic, Program };

struct CapturedFrame {
    u32              width{};
    u32              height{};
    std::vector<u8>  rgba;
    // With CaptureOptions::draw_ids, per pixel: 0 no draw, MeshScene batch + 1, or ~0u for a draw without a
    // pass row. The last forward draw to pass depth and its own discards wins; a translucent draw only at
    // alpha >= 0.5.
    std::vector<u32> draw_ids;
    // The same ids from translucent draws alone, at any alpha above the stock's 1e-4 discard.
    std::vector<u32> translucent_draw_ids;
    // Also with draw_ids, per MeshScene batch: the pixel shader the colour pass drew it with.
    std::vector<ColourShader> colour_shaders;
};

// ★★ THE TONEMAP RESOLVE'S OWN INPUT AND ITS OWN OUTPUT, FROM ONE SUBMIT. `rgba` is the display
//    frame after the resolve and the hardware sRGB encode; `hdr` is the R16G16B16A16_FLOAT surface
//    that `resolve.hlsl` Loads, copied in the same command list and decoded to float here. Because
//    both come out of one frame, a per-pixel comparison between them is an oracle over the SHADER
//    THAT RAN rather than a comparison of two renders — which is the only form of it that can say
//    anything about the compiled DXBC.
struct CapturedHdrFrame {
    u32              width{};
    u32              height{};
    std::vector<u8>  rgba;   // 4 bytes per pixel, top row first
    std::vector<f32> hdr;    // 4 floats per pixel, top row first, LINEAR and untonemapped
};

// ★ THE FAITHFUL STACK IS THE DEFAULT (PREVIEW_C2.md Round 9). Material law, ambient specular, the
//   specular map, the backdrop, rim lighting and bloom together pass all 30 echo_fid floor rows on
//   mpl_arena_a (p01/p02/p05, aligned camera); without bloom, p02 luma_ratio failed (.8775). Each flag
//   below stays so a single term can be turned off to measure it.
//
// The material law: base tint x intensity, emissive, the layer blends. The bake reads it regardless.
inline constexpr bool kPreviewMaterialLawByDefault = true;

// Irradiance-volume lighting (BK13b): dynamic placements from their volume. On: the dynamic term is
// masked out of every echo_fid pose and moves no metric, and with it off every dynamic placement would
// draw the display-referred stand-in (PREVIEW_C1.md). Rowless statics take the engine's black default
// set whatever this says (volume_scene.hpp); that half is no longer behind the flag.
inline constexpr bool kPreviewVolumeLightingByDefault = true;

// Ambient specular from the level's stock reflection probes (BK13c term, PREVIEW_C2 binding). The
// bent-cone occlusion reads 1 (the AO maps are engine resources the preview does not bind); roughness
// and F0 come from layer0_specular_map when kPreviewSpecularMapByDefault is on.
inline constexpr bool kPreviewAmbientSpecularByDefault = true;

// layer0_specular_map shapes the lit surface as the game's PS does [ps 52b2efc7.ll:1240-1252, 2357-2385]:
// diffuse colour = base x (1 - metallic) x diffuse, F0 = lerp(lerp(0.03, base, metallic), overlay(base
// over it), tint). Off, the diffuse is the base colour and F0 lerp(0.03, base, metallicoffset).
inline constexpr bool kPreviewSpecularMapByDefault = true;

// The level's own scene mesh list (BACKDROP2): the sky shell, the horizon light rings, the far panels
// and the under-floor goal strips the engine draws through CGScene::RenderLevelMeshes.
inline constexpr bool kPreviewBackdropByDefault = true;

// The CInstanceModelCR meshes the goal script shows: its highspec row on each goal actor, the tier
// the PC game draws, in the rest colour the script gives it from its CScriptCR team_index override.
// On by default: drawn so, p01 moves toward the game on msssim, edge and luma, de_p90 holds, and every
// shipped-floor row holds (PREVIEW_IM.md). Probe captures leave them out (ProbeContent::instance_models).
inline constexpr bool kPreviewInstanceModelsByDefault = true;

// The CInstanceModelCR meshes on actors with no CScriptCR (the spawn tubes' pieces, the goal's
// score digits). Off by default: drawn, they add an opaque black quad and lime panels the game does
// not show, and every echo_fid p01/p02/p05 row moves away from the game (REFL_R13.md Round 5).
inline constexpr bool kPreviewUnscriptedInstanceModelsByDefault = false;

// layer0 and layer1 rim lighting (codecs::MaterialRimParams), an emissive term of the lit PS, and the
// rim-only PS of glow batches such as the goal dome.
inline constexpr bool kPreviewRimLightingByDefault = true;

// The engine's bloom chain (bloom.hlsl: fs_bloom, fs_downsample, the 17-tap Gaussian, the upscale) added
// by the tonemap resolve. It needs the level's look; without one nothing is added.
inline constexpr bool kPreviewBloomByDefault = true;
// scene.hlsl kPlaceholderProbe, display-referred so it reaches the capture exactly.
inline constexpr unsigned char kPlaceholderProbeRgb[3] = {0, 255, 255};
// The k_time0_x every capture draws at (the capture CLI, the probe captures), so a capture repeats. Stock's
// capture clock is not recoverable from its frames; 0 keeps every pinned capture as it was (SHADER_INT8a).
inline constexpr float kCaptureShaderTime = 0.f;

// The level's runtime lights at level load (BK14, runtime_direct_term.hlsli): the game's forward flags,
// per-instance light-mask and slot gates, and the sun's 4-moment cascades. On: echo_fid's shipped rows on
// mpl_arena_a hold the floor with 0 regressed (p02 de_med 9.8680 -> 9.8678); arena's sun carries mask 0x2
// and every arena static 0x1, so the sun lights none of them, as in game.
inline constexpr bool kPreviewRuntimeLightsByDefault = true;

// The engine's blend passes (BD1): material types routed to their render buckets, blend states from
// CGMaterial::ConvertToBlendState, back-to-front sorting, alpha test. On since the rowless blended
// statics stopped drawing the display-referred stand-in (PREVIEW_C1.md): echo_fid's shipped rows on
// mpl_arena_a then improve with 0 regressed (p01 ssim .6419 -> .6598, luma 1.81 -> 1.05).
inline constexpr bool kPreviewBlendingByDefault = true;

// One blended draw of the last frame, in submission order: the engine render bucket (its index in
// the bucket order, Skirt = 0 first), the squared eye distance to the instance's submesh centre, and
// the batch and MeshScene instance drawn.
struct BlendedDraw {
    u8  bucket{};
    f32 distance_sq{};
    u32 batch{};
    u32 instance{};
};

// A LightmapScene whose textures are uploaded and waiting to be swapped in (prepare_lightmap_scene).
struct PreparedLightmaps;

// Editor-only layers of the viewport (PreviewRenderer::set_view_layers). None is drawn in Game View.
enum class VisPreviewMask : u8 { Off, Ghost, Hide };
enum ViewLayer : u32 {
    kViewMarkers          = 1u << 0,   // the grid, the axes and the marker cube of every actor without a mesh
    kViewBounds           = 1u << 1,   // the level's bounds box
    kViewReflectionProbes = 1u << 2,   // each reflection probe's selection point
    kViewLightingVolumes  = 1u << 3,   // each baked irradiance volume's box
    kViewHiddenInGame     = 1u << 4,   // meshes the game does not draw at rest, drawn with a pink hatch
    kViewMarkerCubes      = 1u << 5,   // UI_GIZMOS R0: the placeholder cube, under kViewMarkers; renderer default on
    kViewVolumetricLights = 1u << 6,   // VOLLIGHT: each volumetric light's hexahedron
    kViewNoGrid           = 1u << 7,   // kViewMarkers without the grid and the axes
};

// UI_GIZMOS R0/G3 (frozen): world-space wire segments, drawn as a line list under kViewMarkers.
struct GizmoWireVertex { f32 pos[3]; u32 rgba; u32 flags; };   // rgba 0xAABBGGRR, display-referred
static_assert(sizeof(GizmoWireVertex) == 20);
enum GizmoWireFlag : u32 { kWireFades = 1u << 0, kWireXray = 1u << 1, kWireSelected = 1u << 2 };
enum class GizmoWireList : u8 { Faint, Highlight };

// COLLVIS: the View > Collision geometry. `fill` is a triangle list drawn double-sided and translucent, pulled toward
// the eye so it never z-fights the render mesh it lies on; `wire` is a line list over it whose first `wire_xray`
// vertices are drawn again, faint, where the scene hides them. Static: uploaded once per set_collision_view.
struct CollisionView {
    std::vector<GizmoWireVertex> fill;
    std::vector<GizmoWireVertex> wire;
    u32                          wire_xray{};
};
inline constexpr std::size_t kMaxOcclusionPoints = 4096;
struct OcclusionResult { u64 serial{}; std::span<const u8> occluded; };

// One canvas row as the renderer draws it: the shell's CanvasRow (canvas_rows.hpp) with no shell types.
enum class CanvasDrawMode : u8 { Override, Free };
enum class CanvasDrawPlacement : u8 { World, Docked, Unplaced };
// A CR15PointerMeshCR strip: the game's runtime surface for a canvas, built in the draw's `world` frame.
struct CanvasCurve {
    f32 width{}, height{}, angle_deg{};
    u32 planes{};
    f32 pivot[2]{};
};
struct CanvasDraw {
    u32                 canvas{};          // index into CanvasSet::canvases
    CanvasDrawMode      mode{CanvasDrawMode::Override};
    CanvasDrawPlacement placement{CanvasDrawPlacement::World};
    std::vector<u32>    placements;        // Override: the receiver's target placements
    u64                 texture{};         // Override: the texture symbol the RT replaces
    Mat4                world{};           // Free: the resolved transform
    f32                 pixels{}, scale_min{}, scale_max{};
    bool                billboard{};
    std::optional<CanvasCurve> curve;      // Override with no model: drawn on this strip at `world`
};
struct CanvasStatus {
    enum class State : u8 { None, Ready, Pending, Plate, Partial } state{State::None};
    PlateReason reason{PlateReason::Count};
    u32         rt_w{}, rt_h{};
};
struct CanvasSet {
    std::vector<CanvasDraw>                         draws;
    std::vector<std::shared_ptr<const CanvasQuads>> canvases;   // nullptr + reason -> plate
    std::vector<PlateReason>                        reasons;
};

class PreviewRenderer;

// A capture in flight (submit_capture): the GPU fence its frame signals and the renderer's serial for it.
struct CaptureTicket {
    u64 fence{};
    u32 slot{};
};
// submit_capture's answer while baked lighting is still uploading: nothing was recorded; submit again later.
inline constexpr const char* kCaptureNotResident = "RND.CAPTURE.NOT_RESIDENT";
// Must-fail arms of the async-capture test: record into the viewport's targets, or drain on a capture resize.
inline bool g_mutant_capture_shares_targets = false;
inline bool g_mutant_capture_drain = false;

// Deletes a preview only once its GPU work is done (or the device is gone). A preview whose queue stalled
// is parked (gpusafe::GpuParking) instead: freeing its heaps and resources under the GPU is a page fault.
struct PreviewRendererDelete {
    void operator()(PreviewRenderer*) const;
};
using PreviewPtr = std::unique_ptr<PreviewRenderer, PreviewRendererDelete>;

// Texture residency for probe capture: Settle raises every streamed texture to its full chain and waits for
// the reads; Frozen streams nothing, so no texture is re-created and no heap rebuilt while faces are in flight.
enum class CaptureResidency : u8 { Streaming, Settle, Frozen };

class PreviewRenderer : public Renderer {
public:
    static Result<PreviewPtr> create(const PreviewOptions&);

    // ── The frozen contract (14 §8) is inherited: render() and last_frame_stats().
    //
    // ★ CONTRACT GAP, reported rather than worked around: `RenderTarget` describes a size and a
    //   format and names NO PIXEL SINK, so a caller holding only the contract signature cannot
    //   obtain the frame it just asked for. `render()` is implemented faithfully — it builds the
    //   scene from the RenderScene's Document, renders at the requested size and updates the stats
    //   — and `capture()` below is the sink the contract is missing.

    // ── The scene ───────────────────────────────────────────────────────────────────────────────
    // Level load. set_scene replaces the placements (and drops the meshes until set_mesh_scene);
    // set_mesh_scene and set_material_scene upload whole buffers and drain the GPU to do it, so
    // they belong to opening a level. Edits go through apply_deltas / set_instance_world below.
    virtual Status                 set_scene(SceneData) = 0;
    // Real level geometry. Uploaded once per level, like the scene: the batches are built on the
    // CPU by build_mesh_scene and this only moves the bytes and records the counts.
    virtual Status                 set_mesh_scene(MeshScene) = 0;
    virtual const MeshScene&       mesh_scene() const noexcept = 0;
    // The level's base-colour textures. Uploaded once per level like the geometry, and indexed BY
    // BATCH, so the forward pass never searches for a material. Passing a default-constructed
    // MaterialScene returns the viewport to flat class colours, which is what it drew before this
    // existed -- and is what the A/B evidence capture uses.
    virtual Status                 set_material_scene(MaterialScene) = 0;
    virtual const MaterialScene&   material_scene() const noexcept = 0;
    // Swaps loaded textures for newer bytes of the same asset without a reload (a Quest stand-in once its
    // compressed conversion is written): each upload moves into the slot texture_swap_slots names, and its texels
    // copy with the next frame, ahead of its draws. Returns how many were taken; the rest are left as they were.
    virtual std::size_t            replace_textures(std::span<TextureUpload>) { return 0; }
    virtual const SceneData&       scene() const noexcept = 0;

    // ★★ THE LEVEL'S LOOK, APPLIED BY THE TONEMAP RESOLVE. Handing it over is what turns the
    //    decoded constants into pixels; `resolve_look` decides whether they CAN be applied, and a
    //    level whose operator this build will not evaluate — or which selects the unimplemented new
    //    grade — comes back with `apply == false` and a reason, and the frame stays untonemapped
    //    rather than being graded with a substituted curve. The Status carries that reason so the
    //    shell can show it; it is NOT a failure of the call.
    virtual Status                 set_look(const LookConstants&) = 0;
    // The level's baked GI (lightmap_scene.hpp). Bound by actor nodeid: every later edit rebinds
    // the renumbered placements (apply_deltas), and a look edit re-reads k_world_ambient. An inactive
    // scene returns every surface to the unlit shade.
    virtual Status                 set_lightmap_scene(LightmapScene) = 0;
    // set_lightmap_scene in two halves, so that the slow one can run on a worker: prepare creates and
    // uploads the textures on a queue of the renderer's own (any thread; calls take turns), install
    // swaps them in (UI thread). The renderer must outlive a prepare in flight.
    virtual std::shared_ptr<PreparedLightmaps> prepare_lightmap_scene(LightmapScene) = 0;
    virtual Status                 install_lightmap_scene(std::shared_ptr<PreparedLightmaps>) = 0;
    virtual const LightmapScene&   lightmaps() const noexcept = 0;
    virtual void                   clear_look() noexcept = 0;
    // The level's fog (perframecb rows 11-14), applied to every lit and emissive surface whether or not the grade is.
    // A default FogBlock draws none. Probe captures stay unfogged.
    virtual void                   set_fog(const FogBlock&) noexcept = 0;
    virtual const ResolvedLook&    look() const noexcept = 0;
    virtual void                   select(std::size_t actor_index) = 0;

    // Bake seams (BAKE design 4.6). The base bodies refuse with BAKE.UNBUILT; the D3D12 preview
    // routes each to its packet's file (internal/bake_routes.hpp), which refuses until that packet lands.
    // A bake binds through set_lightmap_scene (the shell's build_bound_lightmaps).
    virtual Result<CapturedHdrCube> capture_cube(const CubeCaptureRequest&);            // BK7a
    virtual Status set_runtime_lights(std::span<const bakes::BakeLight>);               // BK14; only Runtime* routes drawn
    // Replaces the bound probe cubes with a sidecar of the level's probe count (a bake's own, so a
    // later capture pass reflects our cubes, never the stock ones). Refuses without a bound probe scene.
    virtual Status set_probe_cubes(std::span<const u8> sidecar);
    // Binds a bake's own probe set, resource and sidecar together: its boxes, selection points and cubes replace
    // the bound set's whatever its probe count, and every placement re-picks its probe. The look terms stay.
    // Refuses without a bound probe scene, or a resource build_probe_scene refuses.
    virtual Status set_probe_set(std::span<const u8> resource, std::span<const u8> sidecar);

    // ── Incremental editing (FASTTRACK 4.1). None of these drains the GPU: changed instance
    //    slots are copied through the next frame's upload ring. A transform delta touches only the
    //    moved actors' instances (nothing follows implicitly); add / remove / component deltas re-run
    //    build_scene and re-batch the level's already-decoded meshes. Opening a level is still
    //    set_scene + set_mesh_scene + set_material_scene.
    // A placement whose mesh asset the library lacks (a prop from another level, an import) has
    // just that asset decoded from the AssetSources, appended to the geometry and texture sets,
    // and uploaded with the next frame; without sources it draws as a marker.
    virtual void apply_deltas(std::span<const model::SceneDelta>, const model::Document&) = 0;
    virtual void set_asset_sources(const AssetSources&) = 0;
    // The level bounds box: the kViewBounds bit of set_view_layers.
    virtual void set_show_volumes(bool) = 0;
    // Which editor-only layers the viewport draws (ViewLayer bits); kViewMarkers by default.
    virtual void set_view_layers(u32) = 0;
    // ── UI_GIZMOS R0 (frozen §3.3). Each forwards to its extension's file (preview_hooks.hpp); the
    //    bodies here are the no-ops a renderer without those extensions keeps.
    virtual void request_occlusion(std::span<const Vec3> /*points, <= kMaxOcclusionPoints*/, u64 /*serial*/) {}
    virtual OcclusionResult occlusion() const { return {}; }
    // The Game UI kill switch (design §8.8). Not a ViewLayer: it holds in Game View too. Off releases the
    // canvas extensions' GPU objects through the frame fence; ECHO_NO_GAME_UI=1 keeps it off for good.
    virtual void set_game_ui(bool /*on*/) {}
    // UI_GIZMOS G3: replaces one wire list (pairs of vertices). Drawn depth-tested, then again where hidden at
    // 0.35 alpha for kWireXray segments; kWireFades segments fade out between start_m and end_m from the eye.
    // Not drawn in Game View, in probe faces, in HDR captures or in captures without the selection outline.
    virtual void set_gizmo_wires(GizmoWireList, std::span<const GizmoWireVertex>) {}
    virtual void set_gizmo_wire_fade(f32 /*start_m*/, f32 /*end_m*/) {}
    // VOLLIGHT3: the level's light-shaft volumes, drawn with the game's volumelight shaders after the
    // translucents. Call on a scene change only: the per-volume constants are built here.
    virtual void set_volumetric_lights(std::span<const codecs::VolumetricLight>) {}
    virtual void set_light_shafts(bool /*on*/) {}
    // COLLVIS: the collision view, drawn in the frame's own pass with its camera; null hides it and frees its buffer.
    // Under the same rules as the gizmo wires: never in Game View, probe faces, HDR captures or outline-less captures.
    virtual void set_collision_view(std::shared_ptr<const CollisionView>) {}
    virtual Status set_canvases(std::shared_ptr<const CanvasSet>) { return {}; }
    // LiveScene::set_canvas_shown_placements: the canvas wiring hands back CanvasBind::shown_placements.
    virtual void set_canvas_shown_receivers(std::span<const u32> /*placements*/) {}
    virtual CanvasStatus canvas_status(u64 /*canvas*/) const { return {}; }
    // Game View: the frame the game draws. Every view layer, the selection outline and tint and the
    // stale-lighting hatch are editor-only and left out, whatever set_view_layers holds. Off by default.
    virtual void set_game_view(bool) = 0;
    // Face mode (MATERIALS_SPLITTER 6.10): everything but the selection draws dimmed. Editor view only.
    virtual void set_dim_unselected(bool) {}
    // Family layers (the war room under a combat map) draw half grey and dimmed. Editor view only; off by default,
    // so every layer draws as the game draws it.
    virtual void set_dim_layers(bool) {}
    // View > Debug. Editor view only: Game View, face mode, thumbnails and the material ball draw as they always do.
    virtual void set_debug_view(DebugView) {}
    // The visibility preview (VISZONES 5.11): the actors the game culls from the chosen point draw dimmed and tinted
    // (Ghost) or not at all (Hide). Editor view only; Off clears it.
    virtual void set_vis_preview(std::span<const ActorId> /*culled*/, VisPreviewMask) {}
    // The user's Hide and Lock (ui/view_hide.hpp): hidden actors draw in neither view and pick() skips them; locked
    // actors draw but pick() looks through them. Editor view state only; the bake and the export never see it.
    virtual void set_user_hidden(std::span<const ActorId> /*hidden*/, std::span<const ActorId> /*locked*/) {}
    // Per actor (doc.actors order): 1 where the game does not draw some of its meshes at rest.
    virtual std::vector<u8> actors_hidden_in_game() const = 0;
    // The runtime lights the next frame uploads: each RuntimeLightGpu as the shader reads it, then
    // the set's scalars. Equal bytes draw equal light.
    virtual std::vector<u8> runtime_light_bytes() const = 0;
    // Draw the material law (codecs/material_law.hpp): base tint x intensity, emissive, vertex colour
    // and the unlit blend modes. Off by default, see kPreviewMaterialLawByDefault.
    virtual void set_material_law(bool) = 0;
    // Light rowless surfaces from the irradiance volumes; see kPreviewVolumeLightingByDefault.
    virtual void set_volume_lighting(bool) = 0;
    // Add the reflection probes' ambient specular; see kPreviewAmbientSpecularByDefault.
    virtual void set_ambient_specular(bool) = 0;
    // Shade with layer0_specular_map; see kPreviewSpecularMapByDefault.
    virtual void set_specular_map(bool) = 0;
    // Draw the level's backdrop; see kPreviewBackdropByDefault.
    virtual void set_backdrop(bool) = 0;
    // The backdrop pieces left undrawn (Document::hidden_backdrop, sorted), in the viewport and in probe captures.
    virtual void set_hidden_backdrop(std::span<const model::BackdropPiece>) = 0;
    // Draw CInstanceModelCR meshes (the goals' scripted meshes); see kPreviewInstanceModelsByDefault.
    virtual void set_instance_models(bool) = 0;
    // Draw CInstanceModelCR meshes on unscripted actors; see kPreviewUnscriptedInstanceModelsByDefault.
    virtual void set_unscripted_instance_models(bool) = 0;
    // Add layer0 rim lighting; see kPreviewRimLightingByDefault.
    virtual void set_rim_lighting(bool) = 0;
    // Build and add the level's bloom; see kPreviewBloomByDefault.
    virtual void set_bloom(bool) = 0;
    // The engine clock (k_time0_x, seconds) the animated shaders read; 0 by default. The editor's viewport
    // advances it from a real clock; captures hold it at kCaptureShaderTime.
    virtual void set_shader_time(float seconds) = 0;
    // Draw every pixel that would show a placeholder colour (a class hue standing in for a material)
    // in one exact colour, kPlaceholderProbeRgb, so a capture can count them. Off by default.
    virtual void set_placeholder_probe(bool) = 0;
    // Off, every shader program (shader_programs.hpp) draws with its emissive terms zeroed: the programs' half of
    // probe_capture_tests' emissive-off mutant, whose other half zeroes the batch laws' emissive. On by default.
    virtual void set_program_emissive(bool) = 0;
    // Thumbnail lighting for every later frame; Off by default.
    virtual void set_thumbnail_lighting(ThumbnailLighting) = 0;
    // Draw transparent material types blended, in the engine's bucket order. Off by default, see
    // kPreviewBlendingByDefault. Off, every batch draws in the opaque pass.
    virtual void set_blending(bool) = 0;
    // Replaces one batch's law constants, the live path a material edit of them takes. False when
    // `batch` is not a batch of the current material scene.
    virtual bool set_batch_law(std::size_t batch, const codecs::MaterialLawParams&) = 0;
    virtual bool set_batch_layers(std::size_t batch, const codecs::MaterialLayerLaws&) = 0;
    // The drag path: `world` is the actor's world matrix (column vectors, translation in column 3).
    virtual bool set_instance_world(ActorId, const Mat4& world) = 0;
    virtual void set_selection(std::span<const ActorId>) = 0;
    // Instances whose baked lighting is out of date; they draw with an amber hatch. {} clears it.
    virtual void set_stale_hatch(std::span<const ActorId>) = 0;
    // The out-of-date instances drawn without the hatch: each keeps its last bound bake where its own lightmap rows
    // still resolve, and draws probe-lit where they do not (LiveScene::set_unbaked_fallback). {} clears it.
    virtual void set_unbaked_fallback(std::span<const ActorId>) = 0;
    // Statics the export ships as movables (imports no bake covers): drawn volume-lit under `light_mask`, with no
    // lightmap row, as the game lights them. {} draws every static from its lightmap row again.
    virtual void set_probe_lit(std::span<const ActorId>, u16 light_mask) = 0;
    // The read-only levels drawn with the document (LiveScene::set_layers), dimmed under set_dim_layers; {} clears them. Their
    // meshes decode through the asset sources, so call it after set_asset_sources.
    virtual void set_layers(std::vector<LiveScene::LayerScene>) = 0;
    // Face mode: the placement's selected triangles filled and its hovered face outlined, over the
    // opaque frame and never in a thumbnail or the in-game view. {} clears it.
    virtual void set_face_overlay(FaceOverlay) = 0;
    // CPU: the ray against each placement's bounds, then the triangles of the nearest candidates.
    virtual std::optional<PickHit> pick(const Ray&) const = 0;
    virtual const LiveScene&       live_scene() const noexcept = 0;

    // ── Presentation, optional in every sense ───────────────────────────────────────────────────
    virtual Status attach_window(NativeWindow, u32 width, u32 height) = 0;
    virtual Status resize(u32 width, u32 height) = 0;
    virtual Status render_and_present(const FlyCamera&) = 0;

    // ── Shell-owned viewport. The renderer creates the device and the direct queue with no window;
    //    the shell builds its swapchain and UI on them and gives render_to() its viewport texture.
    //    Depth and HDR intermediates stay renderer-owned and follow the view's size.
    virtual ID3D12Device*       device() const noexcept = 0;
    virtual ID3D12CommandQueue* queue() const noexcept = 0;
    virtual Status              render_to(const RenderTargetView&, const FlyCamera&) = 0;

    // ── The oracle path. Needs no window, and is the same frame graph the window path runs. ─────
    virtual Result<CapturedFrame> capture(const FlyCamera&, u32 width, u32 height,
                                          const CaptureOptions& = {}) = 0;

    // ★ THE NON-BLOCKING CAPTURE (MCP_DESIGN 16.1). submit_capture records and submits the frame and returns at
    //   once; try_collect returns nullopt until the GPU has finished it, and never waits. One capture is in flight at
    //   a time. It renders into its own targets and readback, so viewport frames and synchronous captures taken
    //   meanwhile leave it intact; while baked lighting is staging it answers kCaptureNotResident. Main thread.
    //   shading_ready() is false while pipelines compile, so a caller can refuse instead of waiting for them.
    //   ball_capture_free() is false while a ball capture would answer RND.CAPTURE.BUSY or kCaptureNotResident; it
    //   allocates nothing, so a caller waiting to submit asks it each frame instead of building and submitting a shot.
    //   The defaults return Unsupported.
    virtual bool                                 shading_ready() const;
    virtual bool                                 ball_capture_free() const;
    virtual Result<CaptureTicket>                submit_capture(const FlyCamera&, u32 w, u32 h, const CaptureOptions& = {});
    virtual std::optional<Result<CapturedFrame>> try_collect(CaptureTicket);

    // ★ THE SAME FRAME, PLUS WHAT THE RESOLVE READ. Costs one extra texture copy and one extra
    //   readback buffer, so it is the oracle's path and not the editor's. Everything else about the
    //   frame — the graph, the passes, the constants — is identical to `capture()`.
    virtual Result<CapturedHdrFrame> capture_with_source(const FlyCamera&, u32 width, u32 height) = 0;

    virtual std::span<const StageInfo> stages() const noexcept = 0;
    virtual const PreviewStats&        stats() const noexcept = 0;
    // The forward pipeline states compile on worker threads. Until they finish, render_to and
    // render_and_present draw stand-in shading (no shader programs); every capture waits for them.
    virtual void wait_for_shading() {}
    // True when the last frame drew stand-ins and the full set has finished since, or while lighting is uploading, which
    // moves on one piece with each drawn frame: draw again.
    virtual bool shading_upgrade_ready() const { return false; }
    // For exit: drops the queued pipeline compiles and starts no more. A compile already running finishes on
    // its own; destroying the renderer does not wait for it.
    virtual void abandon_shading() {}
    // While `cancel` is set, a capture's wait for the compiles abandons them instead (a bake or a thumbnail
    // worker being stopped). Null clears it; the flag must outlive its use.
    virtual void set_shading_cancel(const std::atomic<bool>*) {}
    virtual void set_capture_residency(CaptureResidency) {}
    // Keeps the full pipeline states from compiling until a wait (a test seam for the stand-in path).
    virtual void hold_pipelines(bool) {}
    // The most background pipeline compiles that have run at once since the renderer opened.
    virtual unsigned pipeline_compiles_peak() const { return 0; }
    // Per MaterialScene texture, the mip levels resident on the GPU now (0: never uploaded).
    virtual std::span<const u32>       texture_resident_mips() const noexcept { return {}; }
    virtual std::span<const BlendedDraw> blended_order() const noexcept = 0;
    virtual std::string_view           adapter_name() const noexcept = 0;
    virtual bool                       has_window() const noexcept = 0;
    // Where the floor grid lies, in world metres; 0 until set.
    virtual void set_grid_height(f32) {}
    // While held, the frames shown on screen neither load nor drop texture levels.
    virtual void hold_textures(bool) {}
    // `line_only`: a line around the selection instead of its wireframe, for editing its materials. `map_light`: it is
    // shaded like everything else instead of in a plain light. Face mode ignores it.
    virtual void set_selection_look(bool /*line_only*/, bool /*map_light*/) {}
};

// C-R1: +1 after every completed rebuild of the GPU chain (shell::rebuild_gpu). A holder of a cached ImTextureID
// keeps the value it cached at and re-acquires when this differs: one compare per drawn texture. Stub: returns 0.
u64 gpu_generation() noexcept;

// W6-RENDER: destroys every GPU object of `renderer` and creates them again on a new device, in place: the object keeps
// its address, so the references the shell's subscriptions hold stay valid. The scene, materials, lightmaps and
// per-frame settings are gone afterwards; the caller feeds them again. Refuses (RND.DEVICE.REMOVED) without
// touching anything while the old queue still runs work it cannot wait out.
Status rebuild_preview_device(PreviewRenderer& renderer, const PreviewOptions& options);

}  // namespace echo::render
