// UI_GIZMOS G5 (design §5.4, §9, §10): which gizmo icon points sit behind the scene. The shell asks with a
// serial; after_depth draws one point per request into a UAV and copies it to a readback slot, which the shell's
// next read hands over once the frame fence has passed it. Nothing waits: a busy ring keeps the request for a
// later frame, and the shell dims by the newest finished answer.
#include "preview_hooks.hpp"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <vector>

#include "occlusion_probe_ps.h"
#include "occlusion_probe_vs.h"

namespace echo::render {
namespace {

constexpr UINT  kSlots = 3;
constexpr UINT  kGrid = 64;   // the shader's viewport: one pixel per point, 64 x 64 = kMaxOcclusionPoints
constexpr f32   kMarginMetres = 0.3f;
constexpr f32   kMarginRelative = 0.02f;
constexpr f32   kTapPixels = 3.f;
static_assert(kGrid * kGrid == kMaxOcclusionPoints);

struct ProbeConstants {
    f32 view_proj[16];
    f32 viewport[2];
    f32 depth_offset;
    f32 depth_scale;
    u32 point_count;
    f32 margin_m;
    f32 margin_rel;
    f32 tap_px;
};
constexpr UINT kConstantWords = sizeof(ProbeConstants) / 4;

class OcclusionProbe final : public PreviewExtension {
public:
    void request(std::span<const Vec3> points, u64 serial) {
        pending_.assign(points.begin(), points.begin() + static_cast<std::ptrdiff_t>((std::min)(points.size(), kMaxOcclusionPoints)));
        pending_serial_ = serial;
        has_pending_ = true;
    }

    OcclusionResult result() const {
        if (fence_ != nullptr) collect(fence_->GetCompletedValue());
        return {result_serial_, result_};
    }

    void after_depth(FrameCtx& ctx) override {
        if (!has_pending_ || ctx.cl == nullptr || ctx.descriptors == nullptr) return;
        if (ctx.probe_face || ctx.exclusive_jobs || ctx.game_view || ctx.width == 0 || ctx.height == 0) return;
        if (ctx.proj.m[3][2] == 0.f || ctx.frame_fence == last_fence_) return;
        if (!ready_ && !create(ctx.descriptors->device)) return;
        fence_ = ctx.fence;
        if (fence_ != nullptr) collect(fence_->GetCompletedValue());
        const auto free_slot = std::find_if(slots_.begin(), slots_.end(), [](const Slot& s) { return s.fence == 0; });
        if (free_slot == slots_.end()) return;
        Slot& slot = *free_slot;

        const u32 count = static_cast<u32>(pending_.size());
        if (count > 0) std::memcpy(slot.points_cpu, pending_.data(), pending_.size() * sizeof(Vec3));
        slot.serial = pending_serial_;
        slot.count = count;
        slot.fence = ctx.frame_fence;
        last_fence_ = ctx.frame_fence;
        has_pending_ = false;
        if (count == 0) return;

        ProbeConstants constants{};
        std::memcpy(constants.view_proj, ctx.view_proj.m, sizeof constants.view_proj);
        constants.viewport[0] = static_cast<f32>(ctx.width);
        constants.viewport[1] = static_cast<f32>(ctx.height);
        constants.depth_offset = ctx.proj.m[2][2] / ctx.proj.m[3][2];
        constants.depth_scale = ctx.proj.m[2][3];
        constants.point_count = count;
        constants.margin_m = kMarginMetres;
        constants.margin_rel = kMarginRelative;
        constants.tap_px = kTapPixels;

        // The output buffer starts each command list in COMMON (buffers decay after ExecuteCommandLists), so the
        // draw promotes it to UNORDERED_ACCESS and only the copy needs a barrier.
        ID3D12GraphicsCommandList* cl = ctx.cl;
        const D3D12_VIEWPORT viewport{0.f, 0.f, static_cast<FLOAT>(kGrid), static_cast<FLOAT>(kGrid), 0.f, 1.f};
        const D3D12_RECT     scissor{0, 0, static_cast<LONG>(kGrid), static_cast<LONG>(kGrid)};
        cl->OMSetRenderTargets(0, nullptr, FALSE, nullptr);
        cl->RSSetViewports(1, &viewport);
        cl->RSSetScissorRects(1, &scissor);
        cl->SetGraphicsRootSignature(root_.get());
        cl->SetPipelineState(pso_.get());
        cl->SetGraphicsRoot32BitConstants(0, kConstantWords, &constants, 0);
        cl->SetGraphicsRootShaderResourceView(1, slot.points->GetGPUVirtualAddress());
        cl->SetGraphicsRootUnorderedAccessView(2, output_->GetGPUVirtualAddress());
        cl->SetGraphicsRootDescriptorTable(3, ctx.scene_depth_srv);
        cl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_POINTLIST);
        cl->DrawInstanced(count, 1, 0, 0);

        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition.pResource = output_.get();
        barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
        cl->ResourceBarrier(1, &barrier);
        cl->CopyBufferRegion(slot.readback.get(), 0, output_.get(), 0, UINT64{count} * sizeof(u32));
    }

private:
    struct Slot {
        dx::Com<ID3D12Resource> points;     // upload heap, mapped for the slot's life
        dx::Com<ID3D12Resource> readback;
        Vec3*                   points_cpu{};
        u64                     fence{};    // 0 = free; otherwise the frame that wrote it
        u64                     serial{};
        u32                     count{};
    };

    bool create(ID3D12Device* device) {
        if (failed_ || device == nullptr) return false;
        D3D12_DESCRIPTOR_RANGE depth_range{};
        depth_range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        depth_range.NumDescriptors = 1;
        depth_range.BaseShaderRegister = 1;
        depth_range.OffsetInDescriptorsFromTableStart = 0;
        D3D12_ROOT_PARAMETER params[4]{};
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[0].Constants.Num32BitValues = kConstantWords;
        params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
        params[1].Descriptor.ShaderRegister = 0;
        params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
        params[2].Descriptor.ShaderRegister = 0;
        params[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[3].DescriptorTable.NumDescriptorRanges = 1;
        params[3].DescriptorTable.pDescriptorRanges = &depth_range;
        for (D3D12_ROOT_PARAMETER& p : params) p.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        D3D12_ROOT_SIGNATURE_DESC root_desc{};
        root_desc.NumParameters = 4;
        root_desc.pParameters = params;
        dx::Com<ID3DBlob> blob;
        dx::Com<ID3DBlob> error;
        HRESULT hr = D3D12SerializeRootSignature(&root_desc, D3D_ROOT_SIGNATURE_VERSION_1, blob.put(), error.put());
        if (SUCCEEDED(hr)) hr = device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(root_.put()));

        D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
        desc.pRootSignature = root_.get();
        desc.VS = {kOcclusionProbeVs, sizeof kOcclusionProbeVs};
        desc.PS = {kOcclusionProbePs, sizeof kOcclusionProbePs};
        desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT;
        desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        desc.RasterizerState.DepthClipEnable = TRUE;
        desc.BlendState.RenderTarget[0].RenderTargetWriteMask = 0;
        desc.SampleMask = UINT_MAX;
        desc.NumRenderTargets = 0;
        desc.SampleDesc.Count = 1;
        if (SUCCEEDED(hr)) hr = dx::create_pipeline(device, "occlusion-probe", &desc, IID_PPV_ARGS(pso_.put()));

        const auto buffer = [&](D3D12_HEAP_TYPE heap, UINT64 bytes, D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES state,
                                dx::Com<ID3D12Resource>& out) {
            if (FAILED(hr)) return;
            const D3D12_HEAP_PROPERTIES props = dx::heap_props(heap);
            const D3D12_RESOURCE_DESC   rdesc = dx::buffer_desc(bytes, flags);
            hr = device->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &rdesc, state, nullptr, IID_PPV_ARGS(out.put()));
        };
        buffer(D3D12_HEAP_TYPE_DEFAULT, kMaxOcclusionPoints * sizeof(u32), D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
               D3D12_RESOURCE_STATE_COMMON, output_);
        for (Slot& slot : slots_) {
            buffer(D3D12_HEAP_TYPE_UPLOAD, kMaxOcclusionPoints * sizeof(Vec3), D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ,
                   slot.points);
            buffer(D3D12_HEAP_TYPE_READBACK, kMaxOcclusionPoints * sizeof(u32), D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST,
                   slot.readback);
            const D3D12_RANGE no_read{0, 0};
            if (SUCCEEDED(hr)) hr = slot.points->Map(0, &no_read, reinterpret_cast<void**>(&slot.points_cpu));
        }
        if (FAILED(hr)) {
            std::fprintf(stderr, "occlusion probe: creation failed (0x%08lX); gizmo icons are not dimmed behind walls\n", static_cast<unsigned long>(hr));
            failed_ = true;
            return false;
        }
        ready_ = true;
        return true;
    }

    // Hands over the newest slot whose frame has finished and frees every finished slot. Called from the shell's
    // read as well as from a frame, because the viewport renders on demand: no later frame may come to do it.
    void collect(u64 completed) const {
        for (Slot& slot : slots_) {
            if (slot.fence == 0 || slot.fence > completed) continue;
            if (slot.serial >= result_serial_) harvest(slot);
            slot.fence = 0;
        }
    }

    void harvest(const Slot& slot) const {
        result_.assign(slot.count, 0);
        if (slot.count > 0) {
            const D3D12_RANGE range{0, slot.count * sizeof(u32)};
            void*             raw = nullptr;
            if (FAILED(slot.readback->Map(0, &range, &raw))) return;
            const u32* flags = static_cast<const u32*>(raw);
            for (u32 i = 0; i < slot.count; ++i) result_[i] = flags[i] != 0 ? 1 : 0;
            const D3D12_RANGE nothing{0, 0};
            slot.readback->Unmap(0, &nothing);
        }
        result_serial_ = slot.serial;
    }

    dx::Com<ID3D12RootSignature> root_;
    dx::Com<ID3D12PipelineState> pso_;
    dx::Com<ID3D12Resource>      output_;
    mutable std::array<Slot, kSlots> slots_;
    bool                         ready_{}, failed_{};
    u64                          last_fence_{};
    std::vector<Vec3>            pending_;
    u64                          pending_serial_{};
    bool                         has_pending_{};
    ID3D12Fence*                 fence_{};
    mutable std::vector<u8>      result_;
    mutable u64                  result_serial_{};
};

}  // namespace

std::unique_ptr<PreviewExtension> make_occlusion_probe(PreviewRenderer&) { return std::make_unique<OcclusionProbe>(); }

void occlusion_request(PreviewExtension* probe, std::span<const Vec3> points, u64 serial) {
    if (probe != nullptr) static_cast<OcclusionProbe*>(probe)->request(points, serial);
}

OcclusionResult occlusion_result(const PreviewExtension* probe) {
    return probe != nullptr ? static_cast<const OcclusionProbe*>(probe)->result() : OcclusionResult{};
}

}  // namespace echo::render
