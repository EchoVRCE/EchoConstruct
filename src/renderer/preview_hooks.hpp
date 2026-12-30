#pragma once
// UI_GIZMOS R0 (design §3.3, §4, §10): the seam the gizmo and canvas passes plug into the D3D12 preview.
// Internal to the renderer. Each extension records into the frame's own command list; nothing here
// submits work, waits on the GPU or frees an object the GPU may still read (FrameCtx::retire).
#include <functional>
#include <memory>
#include <span>

#include <d3d12.h>

#include <echo/renderer/preview.hpp>

#include "internal/d3d12_util.hpp"

namespace echo::render {

// An extension's own block of the frame's shader-visible heap. The preview replaces the heap when the
// level's textures outgrow it; `generation` changes then, and every descriptor must be written again.
struct DescriptorAlloc {
    ID3D12Device*               device{};
    D3D12_CPU_DESCRIPTOR_HANDLE cpu{};
    D3D12_GPU_DESCRIPTOR_HANDLE gpu{};
    u32                         increment{};
    u32                         count{};
    u64                         generation{};
    D3D12_CPU_DESCRIPTOR_HANDLE cpu_at(u32 i) const noexcept { return {cpu.ptr + static_cast<SIZE_T>(i) * increment}; }
    D3D12_GPU_DESCRIPTOR_HANDLE gpu_at(u32 i) const noexcept { return {gpu.ptr + static_cast<UINT64>(i) * increment}; }
};
inline constexpr u32 kExtensionDescriptors = 4096;   // per extension; the canvas raster publishes one per screen, for three frames
inline constexpr u32 kMaxPreviewExtensions = 8;

// What a hook may use. The frame's descriptor heap stays bound; root signature, pipeline state, render
// targets and viewport are the extension's to set, and the preview restores its own after each hook.
struct FrameCtx {
    ID3D12GraphicsCommandList* cl{};               // null in release_all outside a frame
    u64                        frame_fence{};      // the fence value this frame signals
    ID3D12Fence*               fence{};            // G5: the fence frame_fence is signalled on (a later read sees it pass)
    bool                       game_view{}, capture{}, probe_face{}, exclusive_jobs{};
    bool                       game_ui{};          // the kill switch: off, no game GUI pipeline may be created or run
    D3D12_GPU_DESCRIPTOR_HANDLE scene_depth_srv{}; // opaque and alpha-tested depth, readable from after_depth on
    Mat4                       view{}, proj{};     // the camera's; zero for a probe face
    Mat4                       view_proj{};        // always set
    u32                        width{}, height{};
    std::function<void(dx::Com<ID3D12Pageable>)> retire;   // freed once frame_fence completes
    DescriptorAlloc*           descriptors{};
};

class PreviewExtension {
public:
    virtual ~PreviewExtension() = default;
    virtual void upload(FrameCtx&) {}        // before any pass; copies queued data
    virtual void pre_scene(FrameCtx&) {}     // canvas raster
    virtual void after_depth(FrameCtx&) {}   // occlusion dispatch; scene depth is readable
    virtual void post_opaque(FrameCtx&) {}   // World canvas quads (depth-tested, blended)
    virtual void overlay(FrameCtx&) {}       // wires, Docked camera-docked canvases
    // At the base-colour and emissive binds of each shaded draw of a batch's instances from `instance` (an offset
    // into the batch's run), for as many instances as texture_run returned for that start.
    virtual bool remap_texture(u32 /*batch*/, u32 /*instance*/, u64 /*texture_symbol*/, D3D12_GPU_DESCRIPTOR_HANDLE& /*out*/) { return false; }
    // How many of the `count` instances from `first` take the same remap_texture result for this texture. The
    // batch is drawn in runs of that length, so receivers sharing a mesh batch each keep their own texture.
    virtual u32 texture_run(u32 /*batch*/, u32 /*first*/, u32 count, u64 /*texture_symbol*/) { return count; }
    virtual void release_all(FrameCtx&) {}   // device reset / kill switch: retire everything
};

// The extension passes, each in its own file (stub R0 -> the named packet). G3's gizmo wires are not one:
// they landed as the preview's own pass (internal/gizmo_wire_pass.hpp). The concrete Preview is local to
// preview_d3d12.cpp, so the factories take the public renderer.
std::unique_ptr<PreviewExtension> make_occlusion_probe(PreviewRenderer&);   // occlusion_probe.cpp  (G5)
std::unique_ptr<PreviewExtension> make_canvas_raster(PreviewRenderer&);     // canvas_raster.cpp    (U3)
std::unique_ptr<PreviewExtension> make_canvas_bind(PreviewRenderer&);       // canvas_bind.cpp      (U4)

// The public virtuals' forwarders. Each lives in its pass's file and receives the extension that file's
// factory made (a null one when the factory returned null).
void            occlusion_request(PreviewExtension*, std::span<const Vec3> points, u64 serial);
OcclusionResult occlusion_result(const PreviewExtension*);
Status          canvas_raster_set(PreviewExtension*, std::shared_ptr<const CanvasSet>);
CanvasStatus    canvas_raster_status(const PreviewExtension*, u64 canvas);
void            canvas_bind_set(PreviewExtension*, std::shared_ptr<const CanvasSet>);

// Test seam: adds an extension after the four. `game_ui` puts it under the kill switch (set_game_ui(false)
// calls its release_all). False when the renderer is not the D3D12 preview or the list is full.
bool add_preview_extension(PreviewRenderer&, std::unique_ptr<PreviewExtension>, bool game_ui);

}  // namespace echo::render
