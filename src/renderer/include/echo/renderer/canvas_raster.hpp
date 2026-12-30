#pragma once

// UI_GIZMOS U3 (design §8.5, §8.7, §8.8, §10): the game's UI canvases rendered into render targets with the
// game's shipped GUI shaders (gui_shader_contract.hpp), inside the preview's own frame.
//
// Settled from libr15 and the shipped bytecode:
//   - the draw mode picks the pipeline entry as RenderSingleDraw does: 0 gui_ps, 1 gui_truetype_ps,
//     2 gui_mcsdf_ps, 3 gui_color_mask_ps;
//   - a canvas RT is R8G8B8A8_UNORM_SRGB with a full mip chain, regenerated after each render
//     (AutogenMipmaps + UpdateMipMap), cleared to transparent black;
//   - blend: colour SrcAlpha / InvSrcAlpha, alpha One / InvSrcAlpha.

#include <functional>
#include <memory>
#include <span>
#include <vector>

#include <echo/renderer/canvas_layout.hpp>
#include <echo/renderer/preview.hpp>
#include <echo_contracts.hpp>

struct ID3D12Device;
struct ID3D12Resource;

namespace echo::render {

struct TextureProvider;

inline constexpr u64 kCanvasBudgetBytes = 96ull << 20;
inline constexpr u64 kCanvasTextureKeepBytes = 64ull << 20;   // past this a new set frees the textures none of its canvases names
inline constexpr u32 kCanvasMaxSide = 2048;     // a larger canvas renders at the largest scale that fits
inline constexpr u32 kCanvasMinSide = 512;      // the over-budget rule halves no RT below this longest side
inline constexpr u32 kCanvasesPerFrame = 2;
inline constexpr u32 kCanvasQuadsPerFrame = 20000;

// Where the raster reads what the canvases name. All three are needed before anything renders; until then
// every canvas stays Pending.
struct CanvasRasterSources {
    TextureProvider*                                    textures{};   // sprite textures and glyph atlases
    std::function<bool(u64 symbol, std::vector<u8>&)>   shader;       // CGStandaloneShaderResourceWin10 bytes
    std::vector<u8>                                     ui_font_ttf;  // the editor's own font, for plates
};

u32 canvas_mip_count(u32 width, u32 height) noexcept;
u64 canvas_rt_bytes(u32 width, u32 height) noexcept;   // RGBA8 with its full mip chain

// The §8.5 memory rule over the canvases of one set, with no GPU in it, so the order it picks is testable.
class CanvasPool {
public:
    struct Entry {
        u32  width{}, height{};       // the canvas's own size
        u32  rt_w{}, rt_h{};          // what it renders at; 0 = holds no RT
        bool preview_only{};          // Docked or Unplaced
        bool shown{};                 // drawn or previewed this frame
        u64  last_visible{};          // frame number
        bool evicted{};               // OverBudget
        u32  max_side{kCanvasMaxSide};   // the longest side reserve gives it
        bool needs_render{};
    };
    explicit CanvasPool(u64 budget = kCanvasBudgetBytes) : budget_(budget) {}

    void reset(std::size_t count);
    Entry&       at(std::size_t i) { return entries_[i]; }
    const Entry& at(std::size_t i) const { return entries_[i]; }
    std::size_t  size() const noexcept { return entries_.size(); }
    u64          used() const noexcept { return used_; }
    u64          budget() const noexcept { return budget_; }
    void         set_enforced(bool on) { enforced_ = on; }   // the over-budget test's must-fail turns it off

    // Gives entry i an RT for its canvas (capped at kCanvasMaxSide). To fit it: retire preview-only RTs not
    // shown this frame; halve the largest RT, longest side down to kCanvasMinSide, which queues it again;
    // evict the least recently visible. False when i itself ends evicted. `released` gets every entry whose
    // RT went away, in the order it went.
    bool reserve(std::size_t i, std::vector<std::size_t>& released);
    void release(std::size_t i);
    // True when entry i, `max_side` long at most, fits with every other entry shown this frame keeping its RT.
    bool fits_beside_shown(std::size_t i, u32 max_side) const;
    void recount();   // after entries were given RT sizes directly (a set that kept its RTs)

private:
    u64  bytes(const Entry& e) const { return e.rt_w == 0 ? 0 : canvas_rt_bytes(e.rt_w, e.rt_h); }
    bool make_room(std::size_t keep, u64 need, std::vector<std::size_t>& released);

    std::vector<Entry> entries_;
    u64                budget_{};
    u64                used_{};
    bool               enforced_{true};
};

struct CanvasRasterStats {
    u64 pipelines_created{};    // game GUI PSOs; zero while Game UI is off
    u64 canvases_rendered{};
    u64 quads_drawn{};
    u64 retired{};              // RTs and textures handed to the frame fence
    u64 texture_bytes{};        // sprite textures and atlases resident
    u32 textures_missing{};
    u64 sets{};                 // bound sets taken; a preview never adds one
    u64 frames{};               // pre_scene calls with Game UI on
    u64 queue_frames{};         // of those, frames that rendered from the queue
    u64 blocked_frames{};       // of those, frames where a GPU job held the queue back
};

// Two editor-only canvases outside the bound set: whatever the Screens page shows, and the library's pick. They
// render with the bound canvases' pipelines and budget but are never drawn in the scene, Game View or a probe.
enum class PreviewSlot : u8 { Page, Library };
inline constexpr std::size_t kPreviewSlots = 2;

// The raster as the preview runs it. One per PreviewRenderer: make_canvas_raster creates it and registers it,
// canvas_raster_of finds it (U4 binds its RTs; the tests drive it).
class CanvasRaster {
public:
    virtual ~CanvasRaster() = default;
    virtual void set_sources(CanvasRasterSources) = 0;
    virtual CanvasStatus status(u64 canvas) const = 0;
    virtual CanvasStatus status_at(std::size_t set_index) const = 0;
    // The RT (or its plate) as a Texture2D SRV in this frame's heap (a D3D12_GPU_DESCRIPTOR_HANDLE's ptr): valid
    // from pre_scene until the frame ends; 0 when the canvas has neither yet. Asking counts as showing it.
    virtual u64 srv(std::size_t set_index) = 0;
    virtual ID3D12Resource* resource(std::size_t set_index) const = 0;   // PIXEL_SHADER_RESOURCE between frames
    virtual void request_preview(u64 canvas) = 0;                         // queues a Docked/Unplaced canvas
    // Shows `quads` (a plate for `reason` when null) in a preview slot. The same quads object under the same key is
    // a no-op, so a caller may set it every frame; anything else renders once more.
    virtual void            set_preview(PreviewSlot, std::shared_ptr<const CanvasQuads> quads, PlateReason reason, u64 key) = 0;
    virtual void            clear_preview(PreviewSlot) = 0;
    virtual CanvasStatus    preview_status(PreviewSlot) const = 0;        // None while the slot is clear
    virtual ID3D12Resource* preview_resource(PreviewSlot) = 0;            // like resource(); asking counts as showing it
    virtual const CanvasPool& pool() const noexcept = 0;
    virtual const CanvasRasterStats& stats() const noexcept = 0;
    virtual void set_budget_enforced(bool on) = 0;
    // A canvas the next frames will render (shown, not evicted, sources set): the host keeps drawing until false.
    virtual bool work_queued() const = 0;
};

CanvasRaster* canvas_raster_of(PreviewRenderer&);

// The same raster on a device of the caller's, driven through the PreviewExtension hooks (canvas_raster_tests).
class PreviewExtension;
std::unique_ptr<PreviewExtension> make_canvas_raster_for_device(ID3D12Device*);
CanvasRaster*                     as_canvas_raster(PreviewExtension*);

}  // namespace echo::render
