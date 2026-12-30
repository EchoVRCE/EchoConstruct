// UI_GIZMOS U3: canvas raster (design §8.5, §8.7, §8.8, §10). See canvas_raster.hpp for what was settled.
#include "internal/d3d12_util.hpp"
#include "preview_hooks.hpp"

#include <echo/renderer/canvas_raster.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <set>
#include <utility>

#include <echo/renderer/camera.hpp>
#include <echo/renderer/gui_shader_contract.hpp>
#include <echo/renderer/material_scene.hpp>

#include "canvas_mip_ps.h"
#include "canvas_mip_vs.h"

namespace echo::render {

namespace {

using dx::Com;
namespace gui = render::gui;

constexpr DXGI_FORMAT kRtFormat = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
// RTs and plates are typeless so the editor's ImGui can sample the encoded bytes through a UNORM view, as it does the
// viewport; every view the raster makes names kRtFormat.
constexpr DXGI_FORMAT kRtResourceFormat = DXGI_FORMAT_R8G8B8A8_TYPELESS;
constexpr u32 kNullUavs = 8;                 // the block's first descriptors: the u0..u7 table of the root signature
constexpr u32 kRegions = 3;                  // one descriptor region per frame in flight (the preview runs at most 3)
constexpr u32 kRegionSize = (kExtensionDescriptors - kNullUavs) / kRegions;
constexpr u32 kSlotWhiteArray = 1, kSlotWhite2D = 2, kSlotMissingArray = 3, kFirstFreeSlot = 4;
constexpr u32 kQuadsPerDraw = 16383;         // the u16 index pattern covers 65532 vertices
constexpr u32 kMaxMips = 12;                 // 2048 -> 1
constexpr u64 kCbAlign = D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT;
constexpr u64 kBatchConstantBytes = 512 + 256 + 256;   // GuiConstants, GuiVsInputs, GuiPsInputs at 256-B placement
constexpr u64 kPerPassBytes = 256;
// A canvas or texture that fails is tried again after 1, 2, 4... frames, and after kLiveRetries only when something
// else draws a frame.
constexpr u32 kLiveRetries = 6;
constexpr u32 kMaxRetryFrames = 64;
constexpr u32 kTextureLoads = 4;
constexpr u32 kUnreadyFrames = 60;           // frames without the game's screen shaders before the screens say so

u64 retry_delay(u32 failures) { return std::min(kMaxRetryFrames, 1u << std::min(failures, 6u)); }

u64 align_up(u64 v, u64 a) { return (v + a - 1) / a * a; }

std::mutex                                             g_registry_mutex;
std::vector<std::pair<PreviewRenderer*, CanvasRaster*>> g_registry;

D3D12_RESOURCE_BARRIER transition(ID3D12Resource* r, u32 sub, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) {
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition = {r, sub, before, after};
    return b;
}

void retire_resource(FrameCtx& ctx, Com<ID3D12Resource>& r, u64& counter) {
    if (!r) return;
    Com<ID3D12Pageable> pageable;
    if (SUCCEEDED(r->QueryInterface(IID_PPV_ARGS(pageable.put())))) {
        ctx.retire(std::move(pageable));
        ++counter;
    }
    r.reset();
}

// A placement copy of `texels` (D3D order, tightly packed per level and slice) into `dst` through `staging`.
bool upload_texture(ID3D12Device* device, ID3D12GraphicsCommandList* cl, ID3D12Resource* dst, const std::vector<u8>& texels,
                    Com<ID3D12Resource>& staging) {
    const D3D12_RESOURCE_DESC desc = dst->GetDesc();
    const u32 subresources = desc.MipLevels * desc.DepthOrArraySize;
    std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> layouts(subresources);
    std::vector<UINT>   rows(subresources);
    std::vector<UINT64> row_bytes(subresources);
    UINT64              total = 0;
    device->GetCopyableFootprints(&desc, 0, subresources, 0, layouts.data(), rows.data(), row_bytes.data(), &total);
    u64 needed = 0;
    for (u32 s = 0; s < subresources; ++s) needed += row_bytes[s] * rows[s];
    if (needed != texels.size()) return false;

    const D3D12_HEAP_PROPERTIES upload{D3D12_HEAP_TYPE_UPLOAD};
    D3D12_RESOURCE_DESC buf{};
    buf.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    buf.Width = total;
    buf.Height = buf.DepthOrArraySize = buf.MipLevels = 1;
    buf.SampleDesc.Count = 1;
    buf.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (FAILED(device->CreateCommittedResource(&upload, D3D12_HEAP_FLAG_NONE, &buf, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                               IID_PPV_ARGS(staging.put()))))
        return false;
    u8* mapped = nullptr;
    if (FAILED(staging->Map(0, nullptr, reinterpret_cast<void**>(&mapped)))) return false;
    const u8* src = texels.data();
    for (u32 s = 0; s < subresources; ++s) {
        for (UINT r = 0; r < rows[s]; ++r)
            std::memcpy(mapped + layouts[s].Offset + static_cast<u64>(r) * layouts[s].Footprint.RowPitch, src + r * row_bytes[s], row_bytes[s]);
        src += row_bytes[s] * rows[s];
    }
    staging->Unmap(0, nullptr);
    for (u32 s = 0; s < subresources; ++s) {
        D3D12_TEXTURE_COPY_LOCATION to{dst, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
        to.SubresourceIndex = s;
        D3D12_TEXTURE_COPY_LOCATION from{staging.get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
        from.PlacedFootprint = layouts[s];
        cl->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
    }
    const D3D12_RESOURCE_BARRIER to_read = transition(dst, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COPY_DEST,
                                                      D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    cl->ResourceBarrier(1, &to_read);
    return true;
}

Com<ID3D12Resource> create_texture(ID3D12Device* device, DXGI_FORMAT format, u32 w, u32 h, u32 mips, u32 slices,
                                   D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES state) {
    const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width = w;
    desc.Height = h;
    desc.DepthOrArraySize = static_cast<UINT16>(slices);
    desc.MipLevels = static_cast<UINT16>(mips);
    desc.Format = format;
    desc.SampleDesc.Count = 1;
    desc.Flags = flags;
    D3D12_CLEAR_VALUE clear{};
    clear.Format = format == kRtResourceFormat ? kRtFormat : format;   // transparent black
    Com<ID3D12Resource> out;
    const bool rt = (flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) != 0;
    if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, state, rt ? &clear : nullptr, IID_PPV_ARGS(out.put()))))
        out.reset();
    return out;
}

class CanvasRasterPass final : public PreviewExtension, public CanvasRaster {
public:
    CanvasRasterPass(ID3D12Device* device, PreviewRenderer* owner) : device_(device), owner_(owner) {
        slots_.resize(kPreviewSlots);
        pool_.reset(kPreviewSlots);
        for (std::size_t k = 0; k < kPreviewSlots; ++k) pool_.at(k).preview_only = true;
        if (owner_ != nullptr) {
            std::lock_guard lock(g_registry_mutex);
            g_registry.emplace_back(owner_, this);
        }
    }
    ~CanvasRasterPass() override {
        if (owner_ == nullptr) return;
        std::lock_guard lock(g_registry_mutex);
        std::erase_if(g_registry, [this](const auto& e) { return e.second == this; });
    }

    // ── CanvasRaster ──────────────────────────────────────────────────────────────────────────────
    void set_sources(CanvasRasterSources sources) override { sources_ = std::move(sources); }

    CanvasStatus status(u64 canvas) const override {
        for (std::size_t i = 0; i < bound_count_; ++i)
            if (slots_[i].quads && slots_[i].quads->canvas == canvas) return status_at(i);
        return {};
    }

    CanvasStatus status_at(std::size_t i) const override {
        if (i >= slots_.size()) return {};
        const Slot&             s = slots_[i];
        const CanvasPool::Entry& e = pool_.at(i);
        CanvasStatus out;
        out.rt_w = e.rt_w;
        out.rt_h = e.rt_h;
        if (!s.quads) {
            out.state = CanvasStatus::State::Plate;
            out.reason = s.reason;
        } else if (e.evicted) {
            out.state = CanvasStatus::State::Plate;
            out.reason = PlateReason::OverBudget;
        } else if (!s.rendered && (s.failures >= kLiveRetries || unready_frames_ >= kUnreadyFrames)) {
            out.state = CanvasStatus::State::Plate;
            out.reason = PlateReason::DrawFailed;
        } else if (!s.rendered || e.needs_render) {
            out.state = CanvasStatus::State::Pending;
            out.reason = PlateReason::Pending;
        } else {
            out.state = s.partial ? CanvasStatus::State::Partial : CanvasStatus::State::Ready;
        }
        return out;
    }

    u64 srv(std::size_t i) override {
        if (i >= slots_.size() || frame_descriptors_ == nullptr) return 0;
        pool_.at(i).shown = true;
        pool_.at(i).last_visible = frame_number_;
        return slots_[i].published.ptr;
    }

    ID3D12Resource* resource(std::size_t i) const override {
        if (i >= slots_.size()) return nullptr;
        const Slot& s = slots_[i];
        return s.rendered && s.rt ? s.rt.get() : s.plate;
    }

    void request_preview(u64 canvas) override {
        for (Slot& s : slots_)
            if (s.quads && s.quads->canvas == canvas) s.preview_requested = true;
    }

    void set_preview(PreviewSlot which, std::shared_ptr<const CanvasQuads> quads, PlateReason reason, u64 key) override {
        const std::size_t k = static_cast<std::size_t>(which);
        if (k >= kPreviewSlots) return;
        const std::size_t i = bound_count_ + k;
        Slot&             s = slots_[i];
        if (key != 0 && preview_keys_[k] == key && s.quads == quads && (quads || s.reason == reason)) return;
        preview_keys_[k] = key;
        if (preview_through_set_ && quads) {   // canvas_raster_preview_through_set must-fail: the bound set rebuilt for it
            auto rebuilt = std::make_shared<CanvasSet>(current_set_ ? *current_set_ : CanvasSet{});
            rebuilt->canvases.push_back(quads);
            rebuilt->reasons.push_back(reason);
            const u64 canvas = quads->canvas;
            set(std::move(rebuilt));
            request_preview(canvas);
            return;
        }
        CanvasPool::Entry& e = pool_.at(i);
        const u32 width = quads ? std::max(1u, quads->width) : 0;
        const u32 height = quads ? (square_rt_ ? width : std::max(1u, quads->height)) : 0;
        // The same size keeps the RT and its last image, which the page shows until the new one is drawn.
        if (!quads || width != e.width || height != e.height) {
            if (s.rt) pending_retire_.push_back(std::move(s.rt));
            pool_.release(i);
            s.rendered = false;
        }
        s.failures = 0;
        s.retry_at = 0;
        s.reload = false;
        s.quads = std::move(quads);
        s.reason = s.quads ? PlateReason::Count : reason;
        s.plate = nullptr;
        s.partial = false;
        s.preview_requested = true;
        e.width = width;
        e.height = height;
        e.preview_only = true;
        e.evicted = false;
        e.needs_render = true;
        e.last_visible = frame_number_;
    }

    void clear_preview(PreviewSlot which) override {
        const std::size_t k = static_cast<std::size_t>(which);
        if (k >= kPreviewSlots) return;
        const std::size_t i = bound_count_ + k;
        if (slots_[i].rt) pending_retire_.push_back(std::move(slots_[i].rt));
        pool_.release(i);
        slots_[i] = Slot{};
        pool_.at(i) = CanvasPool::Entry{};
        pool_.at(i).preview_only = true;
        preview_keys_[k] = 0;
    }

    CanvasStatus preview_status(PreviewSlot which) const override {
        const std::size_t k = static_cast<std::size_t>(which);
        if (k >= kPreviewSlots || preview_keys_[k] == 0) return {};
        return status_at(bound_count_ + k);
    }

    ID3D12Resource* preview_resource(PreviewSlot which) override {
        const std::size_t k = static_cast<std::size_t>(which);
        if (k >= kPreviewSlots || preview_keys_[k] == 0) return nullptr;
        const std::size_t i = bound_count_ + k;
        pool_.at(i).shown = true;
        pool_.at(i).last_visible = frame_number_;
        const Slot& s = slots_[i];
        return s.rendered && s.rt ? s.rt.get() : s.plate;
    }

    const CanvasPool&        pool() const noexcept override { return pool_; }
    const CanvasRasterStats& stats() const noexcept override { return stats_; }
    void                     set_budget_enforced(bool on) override { pool_.set_enforced(on); }

    bool work_queued() const override {
        if (sources_.textures == nullptr || !sources_.shader) return false;
        for (std::size_t i = 0; i < slots_.size(); ++i) {
            const Slot&              s = slots_[i];
            const CanvasPool::Entry& e = pool_.at(i);
            if (e.preview_only && !s.preview_requested) continue;
            if (e.evicted ? can_return(i) : wants_render(i) && s.failures < kLiveRetries) return true;
        }
        return false;
    }

    // ── the set ───────────────────────────────────────────────────────────────────────────────────
    // The preview slots ride at the end of the slots, after the bound canvases, and carry over unchanged.
    Status set(std::shared_ptr<const CanvasSet> set) {
        ++stats_.sets;
        const std::size_t count = set ? set->canvases.size() : 0;
        std::vector<Slot> next(count + kPreviewSlots);
        CanvasPool        old_pool = pool_;
        pool_.reset(next.size());
        for (std::size_t i = 0; i < count; ++i) {
            Slot& s = next[i];
            s.quads = set->canvases[i];
            s.reason = i < set->reasons.size() ? set->reasons[i] : PlateReason::MissingAsset;
            CanvasPool::Entry& e = pool_.at(i);
            if (s.quads) {
                e.width = std::max(1u, s.quads->width);
                e.height = square_rt_ ? e.width : std::max(1u, s.quads->height);
            }
            e.preview_only = true;
        }
        if (set) {
            for (const CanvasDraw& d : set->draws) {
                if (d.canvas >= count) continue;
                Slot& s = next[d.canvas];
                if (d.mode == CanvasDrawMode::Override) {
                    pool_.at(d.canvas).preview_only = false;
                    s.distance = 0.f;
                } else if (d.placement == CanvasDrawPlacement::World) {
                    pool_.at(d.canvas).preview_only = false;
                    s.world_points.push_back(mat4_transform(d.world, {0.f, 0.f, 0.f, 1.f}));
                }
                if (d.placement == CanvasDrawPlacement::Docked && d.mode == CanvasDrawMode::Free) s.docked = true;
            }
        }
        // A canvas whose laid-out quads are the same object keeps its RT: the cache key (symbol, size, fonts)
        // is that object, since the shell lays a canvas out again whenever its fonts or size change. An edited
        // canvas of the same size keeps showing its last image until the new one is drawn.
        for (std::size_t i = 0; i < count; ++i) {
            for (std::size_t j = 0; j < bound_count_; ++j) {
                if (!next[i].quads || !slots_[j].quads || !slots_[j].rt || slots_[j].quads->canvas != next[i].quads->canvas) continue;
                if (old_pool.at(j).width != pool_.at(i).width || old_pool.at(j).height != pool_.at(i).height) continue;
                next[i].rt = std::move(slots_[j].rt);
                next[i].rendered = slots_[j].rendered;
                next[i].partial = slots_[j].partial;
                next[i].reload = slots_[j].reload;
                next[i].retry_at = slots_[j].retry_at;
                CanvasPool::Entry& e = pool_.at(i);
                e.rt_w = old_pool.at(j).rt_w;
                e.rt_h = old_pool.at(j).rt_h;
                e.needs_render = old_pool.at(j).needs_render || slots_[j].quads != next[i].quads;
                break;
            }
        }
        // A screen new to the set gives the pictures that could not be read before another round of loads.
        for (std::size_t i = 0; i < count; ++i) {
            if (!next[i].quads || (next[i].rt && !pool_.at(i).needs_render)) continue;
            for (const u64 symbol : next[i].quads->textures)
                if (const auto t = textures_.find(symbol); t != textures_.end() && t->second.missing && t->second.loads >= kTextureLoads) textures_.erase(t);
        }
        for (std::size_t k = 0; k < kPreviewSlots; ++k) {
            next[count + k] = std::move(slots_[bound_count_ + k]);
            pool_.at(count + k) = old_pool.at(bound_count_ + k);
        }
        for (Slot& s : slots_)
            if (s.rt) pending_retire_.push_back(std::move(s.rt));
        slots_ = std::move(next);
        bound_count_ = count;
        current_set_ = std::move(set);
        pool_.recount();
        drop_unused_textures();
        return {};
    }

    void drop_unused_textures() {
        if (stats_.texture_bytes <= kCanvasTextureKeepBytes) return;
        std::set<u64> used;
        for (const Slot& s : slots_)
            if (s.quads) used.insert(s.quads->textures.begin(), s.quads->textures.end());
        for (auto it = textures_.begin(); it != textures_.end();) {
            Texture& t = it->second;
            if (!t.resource || used.contains(it->first)) {
                ++it;
                continue;
            }
            stats_.texture_bytes -= t.bytes;
            pending_retire_.push_back(std::move(t.resource));
            it = textures_.erase(it);
        }
    }

    // ── PreviewExtension ──────────────────────────────────────────────────────────────────────────
    void upload(FrameCtx& ctx) override {
        for (Com<ID3D12Resource>& r : pending_retire_) retire_resource(ctx, r, stats_.retired);
        pending_retire_.clear();
    }

    void pre_scene(FrameCtx& ctx) override {
        ++frame_number_;
        frame_descriptors_ = nullptr;
        if (ctx.cl == nullptr || ctx.descriptors == nullptr || !ctx.game_ui) return;
        begin_frame(ctx);
        for (std::size_t i = 0; i < pool_.size(); ++i) pool_.at(i).shown = pool_.at(i).last_visible + 1 >= frame_number_;
        ++stats_.frames;
        if (ctx.exclusive_jobs) ++stats_.blocked_frames;
        else if (!ready_to_render(ctx)) ++unready_frames_;
        else {
            unready_frames_ = 0;
            ++stats_.queue_frames;
            render_queue(ctx);
        }
        publish(ctx);
    }

    void release_all(FrameCtx& ctx) override {
        for (Com<ID3D12Resource>& r : pending_retire_) retire_resource(ctx, r, stats_.retired);
        pending_retire_.clear();
        for (std::size_t i = 0; i < slots_.size(); ++i) {
            retire_resource(ctx, slots_[i].rt, stats_.retired);
            slots_[i].rendered = false;
            slots_[i].failures = 0;
            slots_[i].retry_at = 0;
            slots_[i].plate = nullptr;
            slots_[i].published = {};
            pool_.release(i);
            pool_.at(i).evicted = false;
        }
        for (auto& [symbol, t] : textures_) retire_resource(ctx, t.resource, stats_.retired);
        textures_.clear();
        stats_.texture_bytes = 0;
        for (auto& [key, p] : plates_) retire_resource(ctx, p, stats_.retired);
        plates_.clear();
        frame_descriptors_ = nullptr;
        for (Com<ID3D12PipelineState>& p : psos_) retire_pso(ctx, p);
        retire_pso(ctx, mip_pso_);
        retire_resource(ctx, white_, stats_.retired);
        retire_resource(ctx, missing_, stats_.retired);
        retire_resource(ctx, indices_, stats_.retired);
        written_generation_ = ~0ull;
    }

private:
    struct Slot {
        std::shared_ptr<const CanvasQuads> quads;
        PlateReason                        reason{PlateReason::Count};
        Com<ID3D12Resource>                rt;
        ID3D12Resource*                    plate{};       // owned by plates_
        bool                               rendered{}, partial{}, docked{}, preview_requested{};
        f32                                distance{3.4e38f};
        std::vector<Vec4>                  world_points;
        D3D12_GPU_DESCRIPTOR_HANDLE        published{};
        u32                                failures{};      // renders refused in a row
        u64                                retry_at{};      // frame number of the next try
        bool                               reload{};        // a texture it samples failed and has loads left
    };
    struct Texture {
        Com<ID3D12Resource> resource;
        DXGI_FORMAT         format{};
        u32                 slices{1}, mips{1};
        u64                 bytes{};
        bool                missing{};
        u32                 loads{};
        u64                 retry_at{};
    };

    void retire_pso(FrameCtx& ctx, Com<ID3D12PipelineState>& p) {
        if (!p) return;
        Com<ID3D12Pageable> pageable;
        if (SUCCEEDED(p->QueryInterface(IID_PPV_ARGS(pageable.put())))) ctx.retire(std::move(pageable));
        p.reset();
    }

    u32  region_base() const { return kNullUavs + static_cast<u32>(frame_fence_ % kRegions) * kRegionSize; }
    D3D12_CPU_DESCRIPTOR_HANDLE cpu_slot(u32 slot) const { return frame_descriptors_->cpu_at(region_base() + slot); }
    D3D12_GPU_DESCRIPTOR_HANDLE gpu_slot(u32 slot) const { return frame_descriptors_->gpu_at(region_base() + slot); }

    void begin_frame(FrameCtx& ctx) {
        frame_descriptors_ = ctx.descriptors;
        frame_fence_ = ctx.frame_fence;
        next_slot_ = kFirstFreeSlot;
        if (written_generation_ != ctx.descriptors->generation) {
            D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
            uav.Format = DXGI_FORMAT_R32_UINT;
            uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
            for (u32 i = 0; i < kNullUavs; ++i) device_->CreateUnorderedAccessView(nullptr, nullptr, &uav, ctx.descriptors->cpu_at(i));
            written_generation_ = ctx.descriptors->generation;
        }
        if (!white_) create_white(ctx);
        if (white_) {
            D3D12_SHADER_RESOURCE_VIEW_DESC array{};
            array.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            array.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
            array.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            array.Texture2DArray.MipLevels = 1;
            array.Texture2DArray.ArraySize = 1;
            device_->CreateShaderResourceView(white_.get(), &array, cpu_slot(kSlotWhiteArray));
            D3D12_SHADER_RESOURCE_VIEW_DESC flat = array;
            flat.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            flat.Texture2D = {0, 1, 0, 0.f};
            device_->CreateShaderResourceView(white_.get(), &flat, cpu_slot(kSlotWhite2D));
        }
        if (!missing_) missing_ = create_rgba8(ctx, missing_texture_image());
        if (missing_) {
            D3D12_SHADER_RESOURCE_VIEW_DESC array{};
            array.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            array.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
            array.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            array.Texture2DArray.MipLevels = 1;
            array.Texture2DArray.ArraySize = 1;
            device_->CreateShaderResourceView(missing_.get(), &array, cpu_slot(kSlotMissingArray));
        }
    }

    Com<ID3D12Resource> create_rgba8(FrameCtx& ctx, const TexelImage& image) {
        Com<ID3D12Resource> r = create_texture(device_, DXGI_FORMAT_R8G8B8A8_UNORM, image.width, image.height, 1, 1, D3D12_RESOURCE_FLAG_NONE,
                                               D3D12_RESOURCE_STATE_COPY_DEST);
        Com<ID3D12Resource> staging;
        if (!r || !upload_texture(device_, ctx.cl, r.get(), image.rgba, staging)) return {};
        retire_resource(ctx, staging, stats_.retired);
        return r;
    }

    u32 take_slot() { return next_slot_ < kRegionSize ? next_slot_++ : kRegionSize; }

    void create_white(FrameCtx& ctx) {
        white_ = create_texture(device_, DXGI_FORMAT_R8G8B8A8_UNORM, 1, 1, 1, 1, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
        if (!white_) return;
        Com<ID3D12Resource> staging;
        const std::vector<u8> texel{255, 255, 255, 255};
        if (!upload_texture(device_, ctx.cl, white_.get(), texel, staging)) {
            white_.reset();
            return;
        }
        retire_resource(ctx, staging, stats_.retired);
    }

    bool create_indices(FrameCtx& ctx) {
        std::vector<u8> bytes(static_cast<std::size_t>(kQuadsPerDraw) * 6 * sizeof(u16));
        u16* out = reinterpret_cast<u16*>(bytes.data());
        for (u32 q = 0; q < kQuadsPerDraw; ++q)
            for (u32 k = 0; k < 6; ++k) out[q * 6 + k] = static_cast<u16>(q * gui::kVerticesPerQuad + gui::kQuadIndices[k]);
        const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
        const D3D12_HEAP_PROPERTIES upload{D3D12_HEAP_TYPE_UPLOAD};
        D3D12_RESOURCE_DESC buf{};
        buf.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        buf.Width = bytes.size();
        buf.Height = buf.DepthOrArraySize = buf.MipLevels = 1;
        buf.SampleDesc.Count = 1;
        buf.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        Com<ID3D12Resource> staging;
        if (FAILED(device_->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &buf, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(indices_.put())))
            || FAILED(device_->CreateCommittedResource(&upload, D3D12_HEAP_FLAG_NONE, &buf, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                       IID_PPV_ARGS(staging.put())))) {
            indices_.reset();
            return false;
        }
        u8* mapped = nullptr;
        staging->Map(0, nullptr, reinterpret_cast<void**>(&mapped));
        std::memcpy(mapped, bytes.data(), bytes.size());
        staging->Unmap(0, nullptr);
        ctx.cl->CopyBufferRegion(indices_.get(), 0, staging.get(), 0, bytes.size());
        const D3D12_RESOURCE_BARRIER b = transition(indices_.get(), 0, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_INDEX_BUFFER);
        ctx.cl->ResourceBarrier(1, &b);
        retire_resource(ctx, staging, stats_.retired);
        return true;
    }

    // The root signature is the shipped one: RTS0 inside gui_vs's container, byte-identical in all five programs.
    bool create_pipelines(FrameCtx& ctx) {
        if (!root_) {
            if (!load_program(gui::GuiProgram::Vs)) return false;
            const std::vector<u8>& vs = programs_[0];
            if (FAILED(device_->CreateRootSignature(0, vs.data(), vs.size(), IID_PPV_ARGS(root_.put())))) return false;
        }
        if (!mip_root_) {
            D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0};
            D3D12_ROOT_PARAMETER param{};
            param.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            param.DescriptorTable = {1, &range};
            param.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
            D3D12_STATIC_SAMPLER_DESC sampler{};
            sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
            sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
            sampler.MaxLOD = D3D12_FLOAT32_MAX;
            sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
            const D3D12_ROOT_SIGNATURE_DESC desc{1, &param, 1, &sampler, D3D12_ROOT_SIGNATURE_FLAG_NONE};
            Com<ID3DBlob> blob, error;
            if (FAILED(D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1, blob.put(), error.put()))
                || FAILED(device_->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(mip_root_.put()))))
                return false;
        }
        if (!mip_pso_) {
            D3D12_GRAPHICS_PIPELINE_STATE_DESC desc = base_pso_desc();
            desc.pRootSignature = mip_root_.get();
            desc.VS = {kCanvasMipVs, sizeof kCanvasMipVs};
            desc.PS = {kCanvasMipPs, sizeof kCanvasMipPs};
            desc.BlendState.RenderTarget[0].BlendEnable = FALSE;
            if (FAILED(dx::create_pipeline(device_, "canvas mip", &desc, IID_PPV_ARGS(mip_pso_.put())))) return false;
        }
        return indices_ || create_indices(ctx);
    }

    static D3D12_GRAPHICS_PIPELINE_STATE_DESC base_pso_desc() {
        D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
        D3D12_RENDER_TARGET_BLEND_DESC& blend = desc.BlendState.RenderTarget[0];
        blend.BlendEnable = TRUE;
        blend.SrcBlend = D3D12_BLEND_SRC_ALPHA;
        blend.DestBlend = D3D12_BLEND_INV_SRC_ALPHA;
        blend.BlendOp = D3D12_BLEND_OP_ADD;
        blend.SrcBlendAlpha = D3D12_BLEND_ONE;
        blend.DestBlendAlpha = D3D12_BLEND_INV_SRC_ALPHA;
        blend.BlendOpAlpha = D3D12_BLEND_OP_ADD;
        blend.LogicOp = D3D12_LOGIC_OP_NOOP;
        blend.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        desc.SampleMask = 0xFFFFFFFFu;
        desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        desc.RasterizerState.DepthClipEnable = TRUE;
        desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        desc.NumRenderTargets = 1;
        desc.RTVFormats[0] = kRtFormat;
        desc.SampleDesc.Count = 1;
        return desc;
    }

    bool load_program(gui::GuiProgram program) {
        std::vector<u8>& bytes = programs_[static_cast<u32>(program)];
        if (!bytes.empty()) return true;
        std::vector<u8> resource;
        if (!sources_.shader || !sources_.shader(gui::kGuiPrograms[static_cast<u32>(program)].symbol, resource)
            || resource.size() <= gui::kResourceHeaderBytes)
            return false;
        bytes.assign(resource.begin() + gui::kResourceHeaderBytes, resource.end());
        return true;
    }

    // The pipeline entry RenderSingleDraw picks for a draw mode: one shipped PS per mode.
    ID3D12PipelineState* pipeline(gui::GuiPixelProgram program) {
        Com<ID3D12PipelineState>& pso = psos_[static_cast<u32>(program)];
        if (pso) return pso.get();
        static constexpr gui::GuiProgram kPs[4]{gui::GuiProgram::Sprite, gui::GuiProgram::Mcsdf, gui::GuiProgram::TrueType,
                                                gui::GuiProgram::ColorMask};
        const gui::GuiProgram ps = kPs[static_cast<u32>(program)];
        if (!load_program(gui::GuiProgram::Vs) || !load_program(ps)) return nullptr;
        D3D12_GRAPHICS_PIPELINE_STATE_DESC desc = base_pso_desc();
        desc.pRootSignature = root_.get();
        desc.VS = {programs_[0].data(), programs_[0].size()};
        desc.PS = {programs_[static_cast<u32>(ps)].data(), programs_[static_cast<u32>(ps)].size()};
        if (FAILED(dx::create_pipeline(device_, gui::kGuiPrograms[static_cast<u32>(ps)].name.data(), &desc, IID_PPV_ARGS(pso.put())))) {
            pso.reset();
            return nullptr;
        }
        ++stats_.pipelines_created;
        return pso.get();
    }

    bool ready_to_render(FrameCtx& ctx) {
        if (sources_.textures == nullptr || !sources_.shader) return false;
        return create_pipelines(ctx);
    }

    bool wants_render(std::size_t i) const { return slots_[i].quads && (!slots_[i].rendered || pool_.at(i).needs_render || slots_[i].reload); }

    // An evicted canvas that is on show comes back, at the smallest size, once that fits without taking the image of
    // another canvas on show.
    bool can_return(std::size_t i) const {
        const CanvasPool::Entry& e = pool_.at(i);
        return slots_[i].quads && e.evicted && e.shown && pool_.fits_beside_shown(i, kCanvasMinSide);
    }

    // Override and World first, nearest first; Docked and Unplaced only while previewed.
    std::vector<std::size_t> queue(const FrameCtx& ctx) {
        std::vector<std::pair<f32, std::size_t>> order;
        for (std::size_t i = 0; i < slots_.size(); ++i) {
            Slot&                    s = slots_[i];
            CanvasPool::Entry&       e = pool_.at(i);
            if (can_return(i)) {
                e.evicted = false;
                e.max_side = kCanvasMinSide;
            }
            if (e.evicted || !wants_render(i) || frame_number_ < s.retry_at) continue;
            const bool previewed = s.preview_requested || (ctx.game_view && s.docked);
            if (e.preview_only && !previewed) continue;
            f32 distance = s.distance;
            for (const Vec4& p : s.world_points) {
                const Vec4 v = mat4_transform(ctx.view, p);
                distance = std::min(distance, std::sqrt(v.x * v.x + v.y * v.y + v.z * v.z));
            }
            // A preview slot is what the editor is looking at: it goes first.
            order.emplace_back(i >= bound_count_ ? -1.f : e.preview_only ? 3.4e38f : distance, i);
        }
        std::stable_sort(order.begin(), order.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
        std::vector<std::size_t> out;
        for (const auto& [d, i] : order) out.push_back(i);
        return out;
    }

    void render_queue(FrameCtx& ctx) {
        // A canvas that loads its textures takes 10 to 20 ms; the next one then waits for the next frame.
        const auto stop_at = std::chrono::steady_clock::now() + std::chrono::milliseconds(6);
        u32        canvases = 0, quads = 0;
        for (const std::size_t i : queue(ctx)) {
            const u32 n = static_cast<u32>(slots_[i].quads->quads.size());
            if (canvases == kCanvasesPerFrame || (canvases > 0 && quads + n > kCanvasQuadsPerFrame)) break;
            if (canvases > 0 && std::chrono::steady_clock::now() >= stop_at) break;
            std::vector<std::size_t> released;
            const bool fits = pool_.reserve(i, released);
            for (const std::size_t r : released) {
                if (pool_.at(r).rt_w != 0) continue;   // halved: its larger image shows until the smaller one is drawn
                retire_resource(ctx, slots_[r].rt, stats_.retired);
                slots_[r].rendered = false;
            }
            if (!fits) continue;
            if (!render(ctx, i)) {
                ++slots_[i].failures;
                slots_[i].retry_at = frame_number_ + retry_delay(slots_[i].failures);
                continue;
            }
            slots_[i].failures = 0;
            ++canvases;
            quads += n;
        }
    }

    Texture& texture(FrameCtx& ctx, u64 symbol) {
        auto [it, inserted] = textures_.try_emplace(symbol);
        Texture& t = it->second;
        if (!inserted && (!t.missing || t.loads >= kTextureLoads || frame_number_ < t.retry_at)) return t;
        ++t.loads;
        t.retry_at = frame_number_ + 4 * retry_delay(t.loads);
        t.missing = false;
        MaterialSources sources;
        sources.textures = sources_.textures;
        sources.stream_mips = true;
        sources.full_chain = true;
        MaterialScene scene;
        const std::vector<u32> slots = load_textures(std::span<const u64>(&symbol, 1), sources, scene);
        if (slots.empty() || slots[0] == MaterialScene::kNoTexture) {
            t.missing = true;
            if (t.loads == 1) ++stats_.textures_missing;
            return t;
        }
        const TextureUpload& up = scene.textures[slots[0]];
        const u32 mips = static_cast<u32>(up.levels.size());
        t.format = static_cast<DXGI_FORMAT>(up.dxgi_format);
        t.mips = mips;
        t.resource = create_texture(device_, t.format, up.width, up.height, mips, 1, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
        Com<ID3D12Resource> staging;
        if (!t.resource || !upload_texture(device_, ctx.cl, t.resource.get(), up.texels, staging)) {
            t.resource.reset();
            t.missing = true;
            if (t.loads == 1) ++stats_.textures_missing;
            return t;
        }
        retire_resource(ctx, staging, stats_.retired);
        t.bytes = up.texels.size();
        stats_.texture_bytes += t.bytes;
        return t;
    }

    bool render(FrameCtx& ctx, std::size_t index) {
        Slot&              s = slots_[index];
        CanvasPool::Entry& e = pool_.at(index);
        const CanvasQuads& q = *s.quads;
        const u32          mips = canvas_mip_count(e.rt_w, e.rt_h);
        if (next_slot_ + 1 + q.textures.size() + mips + publish_share(index) > kRegionSize) return false;
        for (const CanvasBatch& b : q.batches)
            if (pipeline(b.program) == nullptr) return false;

        // The textures first: their copies and barriers belong before the draws that sample them.
        std::vector<u32> texture_slot(q.textures.size(), kSlotWhiteArray);
        bool             missing = !q.missing.empty();
        u64              retry_at = ~u64{0};   // the first frame a missing texture may load again
        for (std::size_t t = 0; t < q.textures.size(); ++t) {
            if (q.textures[t] == 0) continue;   // DrawRect's null texture: the renderer's white
            Texture& tex = texture(ctx, q.textures[t]);
            if (!tex.resource) {
                missing = true;
                if (tex.loads < kTextureLoads) retry_at = std::min(retry_at, tex.retry_at);
                // Not in the user's install: a checker, never the white a null texture draws.
                if (missing_ && !missing_as_white_) texture_slot[t] = kSlotMissingArray;
                continue;
            }
            D3D12_SHADER_RESOURCE_VIEW_DESC view{};
            view.Format = tex.format;
            view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;   // the shaders sample Texture2DArray (USH)
            view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            view.Texture2DArray.MipLevels = tex.mips;
            view.Texture2DArray.ArraySize = tex.slices;
            texture_slot[t] = take_slot();
            device_->CreateShaderResourceView(tex.resource.get(), &view, cpu_slot(texture_slot[t]));
        }

        // One upload buffer per canvas render: the vertex table, the per-pass constants and each batch's constants.
        const u64 vertex_bytes = std::max<u64>(1, q.quads.size()) * gui::kVerticesPerQuad * sizeof(gui::GuiVertex);
        u64       draws = 0;
        for (const CanvasBatch& b : q.batches) draws += (b.count + kQuadsPerDraw - 1) / kQuadsPerDraw;
        const u64 constants_at = align_up(vertex_bytes, kCbAlign);
        const u64 total = constants_at + kPerPassBytes + draws * kBatchConstantBytes;
        Com<ID3D12Resource> frame_buffer;
        const D3D12_HEAP_PROPERTIES upload{D3D12_HEAP_TYPE_UPLOAD};
        D3D12_RESOURCE_DESC buf{};
        buf.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        buf.Width = total;
        buf.Height = buf.DepthOrArraySize = buf.MipLevels = 1;
        buf.SampleDesc.Count = 1;
        buf.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        u8* mapped = nullptr;
        if (FAILED(device_->CreateCommittedResource(&upload, D3D12_HEAP_FLAG_NONE, &buf, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                    IID_PPV_ARGS(frame_buffer.put())))
            || FAILED(frame_buffer->Map(0, nullptr, reinterpret_cast<void**>(&mapped))))
            return false;
        for (std::size_t k = 0; k < q.quads.size(); ++k)
            std::memcpy(mapped + k * sizeof(q.quads[k].corners), q.quads[k].corners.data(), sizeof(q.quads[k].corners));
        const D3D12_GPU_VIRTUAL_ADDRESS gpu = frame_buffer->GetGPUVirtualAddress();
        const D3D12_DESCRIPTOR_HEAP_DESC rtv_heap{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, kMaxMips, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
        if (!rtvs_ && FAILED(device_->CreateDescriptorHeap(&rtv_heap, IID_PPV_ARGS(rtvs_.put())))) return false;

        // The target last: a render refused above leaves the canvas's last image untouched.
        const bool reusable = s.rt && s.rt->GetDesc().Width == e.rt_w && s.rt->GetDesc().Height == e.rt_h;
        if (reusable) {
            const D3D12_RESOURCE_BARRIER b = transition(s.rt.get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                                        D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
            ctx.cl->ResourceBarrier(1, &b);
        } else {
            Com<ID3D12Resource> rt = create_texture(device_, kRtResourceFormat, e.rt_w, e.rt_h, mips, 1, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
                                                    D3D12_RESOURCE_STATE_RENDER_TARGET);
            if (!rt) return false;
            retire_resource(ctx, s.rt, stats_.retired);
            s.rt = std::move(rt);
        }

        gui::GuiPerPassConstants pass{};
        pass.rt_size[0] = static_cast<f32>(e.rt_w);
        pass.rt_size[1] = static_cast<f32>(e.rt_h);
        pass.inverse_rt_size[0] = 1.f / pass.rt_size[0];
        pass.inverse_rt_size[1] = 1.f / pass.rt_size[1];
        pass.rt_num_samples = 1;
        pass.rt_num_fragments = 1;
        pass.pass_vp_size[0] = pass.rt_size[0];
        pass.pass_vp_size[1] = pass.rt_size[1];
        for (u32 v = 0; v < 2; ++v)
            for (u32 k = 0; k < 4; ++k) pass.pass_view_proj[v][k * 5] = 1.f;
        std::memcpy(mapped + constants_at, &pass, sizeof pass);

        D3D12_SHADER_RESOURCE_VIEW_DESC vertices{};
        vertices.Format = DXGI_FORMAT_UNKNOWN;
        vertices.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        vertices.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        vertices.Buffer.NumElements = static_cast<UINT>(vertex_bytes / sizeof(gui::GuiVertex));
        vertices.Buffer.StructureByteStride = sizeof(gui::GuiVertex);
        const u32 vertex_slot = take_slot();
        device_->CreateShaderResourceView(frame_buffer.get(), &vertices, cpu_slot(vertex_slot));

        const u32 rtv_stride = device_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
        const auto rtv_at = [&](u32 mip) {
            D3D12_CPU_DESCRIPTOR_HANDLE h = rtvs_->GetCPUDescriptorHandleForHeapStart();
            h.ptr += static_cast<SIZE_T>(mip) * rtv_stride;
            D3D12_RENDER_TARGET_VIEW_DESC view{};
            view.Format = kRtFormat;
            view.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
            view.Texture2D.MipSlice = mip;
            device_->CreateRenderTargetView(s.rt.get(), &view, h);
            return h;
        };

        ID3D12GraphicsCommandList* cl = ctx.cl;
        const D3D12_CPU_DESCRIPTOR_HANDLE target = rtv_at(0);
        // Transparent: a receiver blends or clips on the RT's alpha, so the canvas's empty texels show the scene.
        const f32 clear[4]{0.f, 0.f, 0.f, opaque_clear_ ? 1.f : 0.f};
        cl->ClearRenderTargetView(target, clear, 0, nullptr);
        cl->OMSetRenderTargets(1, &target, FALSE, nullptr);
        const D3D12_VIEWPORT viewport{0.f, 0.f, static_cast<f32>(e.rt_w), static_cast<f32>(e.rt_h), 0.f, 1.f};
        const D3D12_RECT     scissor{0, 0, static_cast<LONG>(e.rt_w), static_cast<LONG>(e.rt_h)};
        cl->RSSetViewports(1, &viewport);
        cl->RSSetScissorRects(1, &scissor);
        cl->SetGraphicsRootSignature(root_.get());
        cl->SetGraphicsRootDescriptorTable(gui::kRootUavTable, frame_descriptors_->gpu_at(0));
        cl->SetGraphicsRootDescriptorTable(gui::kRootBindlessTable, gpu_slot(0));
        cl->SetGraphicsRootConstantBufferView(gui::kRootPerPass, gpu + constants_at);
        cl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        const D3D12_INDEX_BUFFER_VIEW ibv{indices_->GetGPUVirtualAddress(), kQuadsPerDraw * 6 * sizeof(u16), DXGI_FORMAT_R16_UINT};
        cl->IASetIndexBuffer(&ibv);

        // The game's k_font_scale is screen pixels per atlas pixel; an RT smaller than the canvas shrinks it.
        const f32 rt_scale = static_cast<f32>(e.rt_w) / static_cast<f32>(e.width);
        const std::array<f32, 16> world = gui::gui_canvas_world(e.width, e.height);
        u64 at = constants_at + kPerPassBytes;
        for (const CanvasBatch& b : q.batches) {
            cl->SetPipelineState(pipeline(b.program));
            for (u32 first = b.first; first < b.first + b.count; first += kQuadsPerDraw) {
                const u32 count = std::min(kQuadsPerDraw, b.first + b.count - first);
                gui::GuiConstants c{};
                c.voffset = first * gui::kVerticesPerQuad;
                c.msdf_range = b.msdf_range;
                c.font_scale = b.font_scale * rt_scale;
                c.msdf_scalefactor = b.msdf_scalefactor;
                for (u32 m = 0; m < 4; ++m) {
                    c.mask_rect[m][2] = static_cast<f32>(e.width);
                    c.mask_rect[m][3] = static_cast<f32>(e.height);
                }
                std::memcpy(c.world, world.data(), sizeof c.world);
                const gui::GuiVsInputs vs{vertex_slot};
                const gui::GuiPsInputs ps{texture_slot[b.texture], {kSlotWhite2D, kSlotWhite2D, kSlotWhite2D, kSlotWhite2D}};
                std::memcpy(mapped + at, &c, sizeof c);
                std::memcpy(mapped + at + 512, &vs, sizeof vs);
                std::memcpy(mapped + at + 768, &ps, sizeof ps);
                cl->SetGraphicsRootConstantBufferView(gui::kRootConstants, gpu + at);
                cl->SetGraphicsRootConstantBufferView(gui::kRootVsInputs, gpu + at + 512);
                cl->SetGraphicsRootConstantBufferView(gui::kRootPsInputs, gpu + at + 768);
                cl->DrawIndexedInstanced(count * 6, 1, 0, 0, 0);
                at += kBatchConstantBytes;
                stats_.quads_drawn += count;
            }
        }
        frame_buffer->Unmap(0, nullptr);
        retire_resource(ctx, frame_buffer, stats_.retired);

        generate_mips(ctx, s.rt.get(), e.rt_w, e.rt_h, mips, rtv_at);
        s.rendered = true;
        s.partial = missing;
        s.reload = retry_at != ~u64{0};
        s.retry_at = s.reload ? retry_at : 0;
        e.needs_render = false;
        ++stats_.canvases_rendered;
        return true;
    }

    template <class RtvAt>
    void generate_mips(FrameCtx& ctx, ID3D12Resource* rt, u32 w, u32 h, u32 mips, const RtvAt& rtv_at) {
        ID3D12GraphicsCommandList* cl = ctx.cl;
        cl->SetGraphicsRootSignature(mip_root_.get());
        cl->SetPipelineState(mip_pso_.get());
        cl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        for (u32 m = 1; m < mips; ++m) {
            const D3D12_RESOURCE_BARRIER b = transition(rt, m - 1, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            cl->ResourceBarrier(1, &b);
            D3D12_SHADER_RESOURCE_VIEW_DESC view{};
            view.Format = kRtFormat;
            view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            view.Texture2D.MostDetailedMip = m - 1;
            view.Texture2D.MipLevels = 1;
            const u32 slot = take_slot();
            device_->CreateShaderResourceView(rt, &view, cpu_slot(slot));
            const D3D12_CPU_DESCRIPTOR_HANDLE target = rtv_at(m);
            cl->OMSetRenderTargets(1, &target, FALSE, nullptr);
            const u32 mw = std::max(1u, w >> m), mh = std::max(1u, h >> m);
            const D3D12_VIEWPORT viewport{0.f, 0.f, static_cast<f32>(mw), static_cast<f32>(mh), 0.f, 1.f};
            const D3D12_RECT     scissor{0, 0, static_cast<LONG>(mw), static_cast<LONG>(mh)};
            cl->RSSetViewports(1, &viewport);
            cl->RSSetScissorRects(1, &scissor);
            cl->SetGraphicsRootDescriptorTable(0, gpu_slot(slot));
            cl->DrawInstanced(3, 1, 0, 0);
        }
        const D3D12_RESOURCE_BARRIER last = transition(rt, mips - 1, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        cl->ResourceBarrier(1, &last);
    }

    ID3D12Resource* plate(FrameCtx& ctx, PlateReason reason, u32 w, u32 h) {
        const u64 key = (static_cast<u64>(reason) << 48) | (static_cast<u64>(w) << 24) | h;
        auto [it, inserted] = plates_.try_emplace(key);
        if (!inserted) return it->second.get();
        const PlateImage image = make_failure_plate(reason, {}, w, h, sources_.ui_font_ttf);
        it->second = create_texture(device_, kRtResourceFormat, image.width, image.height, 1, 1, D3D12_RESOURCE_FLAG_NONE,
                                    D3D12_RESOURCE_STATE_COPY_DEST);
        Com<ID3D12Resource> staging;
        if (!it->second || !upload_texture(device_, ctx.cl, it->second.get(), image.rgba, staging)) {
            it->second.reset();
            return nullptr;
        }
        retire_resource(ctx, staging, stats_.retired);
        return it->second.get();
    }

    // This frame's SRV for every canvas that has an RT or a plate: the RT once rendered, else its plate.
    bool publishable(std::size_t i) const {
        if (i >= bound_count_ && preview_keys_[i - bound_count_] == 0) return false;
        const Slot& s = slots_[i];
        if (s.rendered && s.rt) return true;
        return status_at(i).state == CanvasStatus::State::Plate;
    }

    // The views publish() makes this frame once `rendering` is drawn: one per RT or plate, not one per slot. A level
    // binding more canvases than the region holds (lobby_b2) otherwise never renders any.
    u32 publish_share(std::size_t rendering) const {
        if (reserve_every_slot_) return static_cast<u32>(slots_.size());   // canvas_raster_reserve_every_slot must-fail
        u32 n = 1;
        for (std::size_t i = 0; i < slots_.size(); ++i)
            if (i != rendering && publishable(i)) ++n;
        return n;
    }

    void publish(FrameCtx& ctx) {
        for (std::size_t i = 0; i < slots_.size(); ++i) {
            Slot&                    s = slots_[i];
            const CanvasPool::Entry& e = pool_.at(i);
            s.published = {};
            if (!publishable(i)) continue;
            ID3D12Resource* source = nullptr;
            u32             mips = 1;
            if (s.rendered && s.rt) {
                source = s.rt.get();
                mips = source->GetDesc().MipLevels;
                s.plate = nullptr;
            } else {
                const CanvasStatus st = status_at(i);
                const u32 w = s.quads ? std::min(e.width, 512u) : 512u;
                const u32 h = s.quads ? std::max(1u, static_cast<u32>(static_cast<u64>(e.height) * w / e.width)) : 256u;
                s.plate = plate(ctx, st.reason, w, h);
                source = s.plate;
            }
            const u32 slot = source != nullptr ? take_slot() : kRegionSize;
            if (slot >= kRegionSize) continue;
            D3D12_SHADER_RESOURCE_VIEW_DESC view{};
            view.Format = kRtFormat;
            view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            view.Texture2D.MipLevels = mips;
            device_->CreateShaderResourceView(source, &view, cpu_slot(slot));
            s.published = gpu_slot(slot);
        }
    }

    ID3D12Device*                                    device_{};
    PreviewRenderer*                                 owner_{};
    CanvasRasterSources                              sources_;
    std::vector<Slot>                                slots_;          // the bound set's, then kPreviewSlots
    std::size_t                                      bound_count_{};
    std::shared_ptr<const CanvasSet>                 current_set_;
    std::array<u64, kPreviewSlots>                   preview_keys_{};   // 0: the slot is clear
    CanvasPool                                       pool_;
    CanvasRasterStats                                stats_;
    std::vector<Com<ID3D12Resource>>                 pending_retire_;
    std::map<u64, Texture>                           textures_;
    std::map<u64, Com<ID3D12Resource>>               plates_;
    std::array<std::vector<u8>, 5>                   programs_;
    Com<ID3D12RootSignature>                         root_, mip_root_;
    std::array<Com<ID3D12PipelineState>, 4>          psos_;
    Com<ID3D12PipelineState>                         mip_pso_;
    Com<ID3D12Resource>                              white_, missing_, indices_;
    // canvas_bind_square_rt must-fail: an RT width x width, the shape the game's pool does not make (the pool keys it by the
    // canvas header's width and height).
    const bool opaque_clear_ = [] { std::size_t n = 0; return getenv_s(&n, nullptr, 0, "ECHO_CANVAS_OPAQUE_CLEAR") == 0 && n != 0; }();   // canvas_bind_opaque_clear must-fail
    const bool square_rt_ = [] { std::size_t n = 0; return getenv_s(&n, nullptr, 0, "ECHO_CANVAS_SQUARE_RT") == 0 && n != 0; }();
    const bool preview_through_set_ = [] { std::size_t n = 0; return getenv_s(&n, nullptr, 0, "ECHO_CANVAS_PREVIEW_THROUGH_SET") == 0 && n != 0; }();
    const bool reserve_every_slot_ = [] { std::size_t n = 0; return getenv_s(&n, nullptr, 0, "ECHO_CANVAS_RESERVE_EVERY_SLOT") == 0 && n != 0; }();
    const bool missing_as_white_ = [] { std::size_t n = 0; return getenv_s(&n, nullptr, 0, "ECHO_CANVAS_MISSING_WHITE") == 0 && n != 0; }();   // canvas_raster_missing_white must-fail
    Com<ID3D12DescriptorHeap>                        rtvs_;
    DescriptorAlloc*                                 frame_descriptors_{};
    u64                                              frame_fence_{}, frame_number_{}, written_generation_{~0ull};
    u32                                              next_slot_{kFirstFreeSlot};
    u32                                              unready_frames_{};
};

}  // namespace

// ── CanvasPool ────────────────────────────────────────────────────────────────────────────────────

u32 canvas_mip_count(u32 width, u32 height) noexcept {
    u32 side = std::max(width, height), mips = 1;
    while (side > 1) {
        side >>= 1;
        ++mips;
    }
    return mips;
}

u64 canvas_rt_bytes(u32 width, u32 height) noexcept {
    u64 bytes = 0;
    for (u32 m = 0, n = canvas_mip_count(width, height); m < n; ++m)
        bytes += static_cast<u64>(std::max(1u, width >> m)) * std::max(1u, height >> m) * 4;
    return bytes;
}

void CanvasPool::reset(std::size_t count) {
    entries_.assign(count, Entry{});
    used_ = 0;
}

void CanvasPool::recount() {
    used_ = 0;
    for (const Entry& e : entries_) used_ += bytes(e);
}

void CanvasPool::release(std::size_t i) {
    Entry& e = entries_[i];
    used_ -= bytes(e);
    e.rt_w = e.rt_h = 0;
}

namespace {
// The RT size of a canvas at the largest scale that fits `max_side`, aspect kept.
std::pair<u32, u32> fit_side(u32 w, u32 h, u32 max_side) {
    const u32 longest = std::max(w, h);
    if (longest <= max_side) return {w, h};
    const double s = static_cast<double>(max_side) / longest;
    return {std::max(1u, static_cast<u32>(w * s)), std::max(1u, static_cast<u32>(h * s))};
}
}  // namespace

bool CanvasPool::make_room(std::size_t keep, u64 need, std::vector<std::size_t>& released) {
    while (used_ + need > budget_) {
        bool freed = false;
        for (std::size_t j = 0; j < entries_.size() && !freed; ++j) {
            Entry& e = entries_[j];
            if (j == keep || e.rt_w == 0 || !e.preview_only || e.shown) continue;
            release(j);
            e.needs_render = true;
            released.push_back(j);
            freed = true;
        }
        if (freed) continue;
        std::size_t largest = entries_.size();
        for (std::size_t j = 0; j < entries_.size(); ++j) {
            const Entry& e = entries_[j];
            if (j == keep || e.rt_w == 0 || std::max(e.rt_w, e.rt_h) <= kCanvasMinSide) continue;
            if (largest == entries_.size() || bytes(e) > bytes(entries_[largest])) largest = j;
        }
        if (largest != entries_.size()) {
            Entry& e = entries_[largest];
            const auto [w, h] = fit_side(e.rt_w, e.rt_h, std::max(kCanvasMinSide, std::max(e.rt_w, e.rt_h) / 2));
            used_ -= bytes(e);
            e.rt_w = w;
            e.rt_h = h;
            used_ += bytes(e);
            e.needs_render = true;
            released.push_back(largest);
            continue;
        }
        std::size_t oldest = entries_.size();
        for (std::size_t j = 0; j < entries_.size(); ++j) {
            const Entry& e = entries_[j];
            if (j == keep || e.rt_w == 0) continue;
            if (oldest == entries_.size() || e.last_visible < entries_[oldest].last_visible) oldest = j;
        }
        if (oldest == entries_.size()) return false;
        release(oldest);
        entries_[oldest].evicted = true;
        released.push_back(oldest);
    }
    return true;
}

bool CanvasPool::fits_beside_shown(std::size_t i, u32 max_side) const {
    u64 shown = 0;
    for (std::size_t j = 0; j < entries_.size(); ++j)
        if (j != i && entries_[j].shown) shown += bytes(entries_[j]);
    const auto [w, h] = fit_side(entries_[i].width, entries_[i].height, max_side);
    return shown + canvas_rt_bytes(w, h) <= budget_;
}

bool CanvasPool::reserve(std::size_t i, std::vector<std::size_t>& released) {
    Entry& e = entries_[i];
    if (e.rt_w != 0) return true;   // re-rendering at the size it holds
    const auto [w, h] = fit_side(e.width, e.height, e.max_side);
    const u64 need = canvas_rt_bytes(w, h);
    if (enforced_ && !make_room(i, need, released)) {
        e.evicted = true;
        return false;
    }
    e.rt_w = w;
    e.rt_h = h;
    e.needs_render = true;
    used_ += need;
    return true;
}

// ── the preview's factory and forwarders ──────────────────────────────────────────────────────────

std::unique_ptr<PreviewExtension> make_canvas_raster(PreviewRenderer& renderer) {
    if (renderer.device() == nullptr) return nullptr;
    return std::make_unique<CanvasRasterPass>(renderer.device(), &renderer);
}

std::unique_ptr<PreviewExtension> make_canvas_raster_for_device(ID3D12Device* device) {
    return std::make_unique<CanvasRasterPass>(device, nullptr);
}

CanvasRaster* as_canvas_raster(PreviewExtension* pass) { return dynamic_cast<CanvasRasterPass*>(pass); }

CanvasRaster* canvas_raster_of(PreviewRenderer& renderer) {
    std::lock_guard lock(g_registry_mutex);
    for (const auto& [owner, raster] : g_registry)
        if (owner == &renderer) return raster;
    return nullptr;
}

Status canvas_raster_set(PreviewExtension* pass, std::shared_ptr<const CanvasSet> set) {
    auto* raster = dynamic_cast<CanvasRasterPass*>(pass);
    return raster != nullptr ? raster->set(std::move(set)) : Status{};
}

CanvasStatus canvas_raster_status(const PreviewExtension* pass, u64 canvas) {
    const auto* raster = dynamic_cast<const CanvasRasterPass*>(pass);
    return raster != nullptr ? raster->status(canvas) : CanvasStatus{};
}

}  // namespace echo::render
