#include <echo/codecs/bc_decode.hpp>
#include <echo/renderer/bake.hpp>
#include <echo/renderer/d3d12_select.hpp>

#include "internal/d3d12_util.hpp"
#include "bake/bake_watch.hpp"

#include <echo/foundation/gpu_guard.hpp>

#include <algorithm>
#include <bit>
#include <chrono>
#include <cstring>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "bake_prefilter_cs.h"

namespace echo::render {

namespace {

using dx::Com;
using dx::Tracked;

constexpr DXGI_FORMAT kCubeFormat = DXGI_FORMAT_R16G16B16A16_FLOAT;
constexpr u32         kTexelBytes = 8;
// No fence progress for this long: the GPU is hung. Windows resets a hung card after 2 s, which ends the wait at once;
// a card another program keeps busy may need longer than that for one step.
constexpr ULONGLONG   kStallMs = 10000;

Diagnostic prefilter_failure(std::string message) {
    return {Severity::Blocking, "BAKE.PREFILTER", std::move(message), "prefilter_probe", {}};
}

Diagnostic prefilter_hr(const char* what, HRESULT hr) {
    return prefilter_failure(dx::hr_failed(what, hr) + ".");
}

// A hung GPU may never signal, so the wait gives up when the fence stops moving.
std::optional<Diagnostic> wait_bounded(ID3D12Device* device, ID3D12Fence* fence, u64 value, HANDLE event) {
    u64 seen = fence->GetCompletedValue();
    if (seen < value) {
        const HRESULT hr = fence->SetEventOnCompletion(value, event);
        if (FAILED(hr)) return prefilter_hr("Waiting for the prefilter", hr);
    }
    ULONGLONG moved = GetTickCount64();
    while (seen < value) {
        if (WaitForSingleObject(event, 100) == WAIT_FAILED)
            return prefilter_hr("Waiting for the prefilter", HRESULT_FROM_WIN32(GetLastError()));
        const u64 completed = fence->GetCompletedValue();
        if (completed != seen) {
            seen = completed;
            moved = GetTickCount64();
        } else if (GetTickCount64() - moved >= kStallMs) {
            return prefilter_failure(echo::foundation::with_cause("the GPU made no progress for 10 s, so the prefilter failed",
                                                                  "prefilter stall", device->GetDeviceRemovedReason())
                                     + ".");
        }
    }
    if (seen == UINT64_MAX) {
        echo::gpusafe::note_device_lost(device->GetDeviceRemovedReason(), "the probe prefilter");
        return prefilter_failure(echo::foundation::with_cause("the graphics device was removed during the prefilter",
                                                              "prefilter device removed", device->GetDeviceRemovedReason())
                                 + ".");
    }
    return std::nullopt;
}

// The box chain of one face, mip 0 first; the prefilter's source reads it by solid angle.
std::vector<std::vector<u16>> box_chain(const std::vector<u16>& face, u32 size, u32 mips) {
    std::vector<std::vector<f32>> levels(mips);
    levels[0].resize(face.size());
    std::transform(face.begin(), face.end(), levels[0].begin(), codecs::half_to_float);
    for (u32 m = 1; m < mips; ++m) {
        const u32 s = size >> m;
        const std::vector<f32>& up = levels[m - 1];
        levels[m].resize(static_cast<std::size_t>(s) * s * 4);
        for (u32 y = 0; y < s; ++y) {
            for (u32 x = 0; x < s; ++x) {
                for (u32 c = 0; c < 4; ++c) {
                    const auto at = [&](u32 ux, u32 uy) { return up[(static_cast<std::size_t>(uy) * s * 2 + ux) * 4 + c]; };
                    levels[m][(static_cast<std::size_t>(y) * s + x) * 4 + c] =
                        0.25f * (at(2 * x, 2 * y) + at(2 * x + 1, 2 * y) + at(2 * x, 2 * y + 1) + at(2 * x + 1, 2 * y + 1));
                }
            }
        }
    }
    std::vector<std::vector<u16>> out(mips);
    out[0] = face;
    for (u32 m = 1; m < mips; ++m) {
        out[m].resize(levels[m].size());
        std::transform(levels[m].begin(), levels[m].end(), out[m].begin(), codecs::float_to_half);
    }
    return out;
}

}  // namespace

void PrefilterPace::finished(double ms) {
    if (ms > kSlowMs) strips_ = ms > 4.0 * kSlowMs ? kMaxStrips : std::min(strips_ * 4, kMaxStrips);
    else if (ms < kSlowMs / 8.0) strips_ = std::max(strips_ / 2, 1u);
}

struct ProbePrefilter::Gpu {
    ID3D12Device*                                 device = nullptr;
    Com<ID3D12CommandQueue>                       queue;
    Com<ID3D12CommandAllocator>                   allocator;
    Com<ID3D12GraphicsCommandList>                list;
    Com<ID3D12Fence>                              fence;
    Com<ID3D12RootSignature>                      root;
    Com<ID3D12PipelineState>                      pso;
    std::unique_ptr<void, decltype(&CloseHandle)> event{nullptr, &CloseHandle};
    u64                                           fence_value = 0;
    bool                                          stalled = false;
};

namespace {
// One run's textures, buffers and descriptors; parked whole if its submission stalls.
struct RunObjects {
    Tracked                   source, dest, upload, readback;
    Com<ID3D12DescriptorHeap> heap;
};
}  // namespace

Result<std::unique_ptr<ProbePrefilter>> ProbePrefilter::create(ID3D12Device* device) {
    using R = Result<std::unique_ptr<ProbePrefilter>>;
    auto gpu = std::make_unique<Gpu>();
    gpu->device = device;
    D3D12_COMMAND_QUEUE_DESC queue_desc{};
    queue_desc.Type = D3D12_COMMAND_LIST_TYPE_COMPUTE;
    HRESULT hr = device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(gpu->queue.put()));
    if (SUCCEEDED(hr)) hr = device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_COMPUTE, IID_PPV_ARGS(gpu->allocator.put()));
    if (SUCCEEDED(hr)) {
        hr = device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_COMPUTE, gpu->allocator.get(), nullptr, IID_PPV_ARGS(gpu->list.put()));
    }
    if (SUCCEEDED(hr)) hr = device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(gpu->fence.put()));
    gpu->event.reset(CreateEventW(nullptr, FALSE, FALSE, nullptr));
    if (SUCCEEDED(hr) && !gpu->event) hr = HRESULT_FROM_WIN32(GetLastError());
    if (FAILED(hr)) return R({prefilter_hr("Creating the prefilter queue", hr)});
    hr = device->CreateRootSignature(0, kBakePrefilterCs, sizeof kBakePrefilterCs, IID_PPV_ARGS(gpu->root.put()));
    if (SUCCEEDED(hr)) {
        D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};
        desc.pRootSignature = gpu->root.get();
        desc.CS = {kBakePrefilterCs, sizeof kBakePrefilterCs};
        hr = dx::create_pipeline(device, "prefilter", &desc, IID_PPV_ARGS(gpu->pso.put()));
    }
    if (FAILED(hr)) return R({prefilter_hr("Creating the prefilter pipeline", hr)});
    return R(std::make_unique<ProbePrefilter>(std::move(gpu)));
}

ProbePrefilter::ProbePrefilter(std::unique_ptr<Gpu> gpu) : gpu_(std::move(gpu)) {}

ProbePrefilter::~ProbePrefilter() {
    if (!gpu_ || !gpu_->stalled) return;
    // The stalled submission may still execute from this queue's allocator and list.
    const u64 value = gpu_->fence_value;
    echo::gpusafe::GpuParking::Completed done = echo::gpusafe::fence_progress(gpu_->fence.get());
    echo::gpusafe::GpuParking::instance().park("the probe prefilter's queue", std::move(done), value, std::shared_ptr<Gpu>(std::move(gpu_)));
}

Result<bakes::ProbeCube> prefilter_probe(ID3D12Device* device, const CapturedHdrCube& cube, u32 samples_per_texel) {
    Result<std::unique_ptr<ProbePrefilter>> prefilter = ProbePrefilter::create(device);
    if (!prefilter.ok()) return Result<bakes::ProbeCube>(std::vector<Diagnostic>(prefilter.diagnostics().begin(), prefilter.diagnostics().end()));
    return prefilter.value()->run(cube, samples_per_texel);
}

void probe_bake_log(const std::string& line) {
    std::fprintf(stderr, "%s\n", line.c_str());
    bake::bake_log("%s", line.c_str());
}

Result<bakes::ProbeCube> ProbePrefilter::run(const CapturedHdrCube& cube, u32 samples_per_texel) {
    using R = Result<bakes::ProbeCube>;
    if (gpu_->stalled) return R({prefilter_failure("an earlier prefilter submission stalled; the prefilter is stopped.")});
    max_dispatch_ms_ = 0.0;
    ID3D12Device* device = gpu_->device;
    using R = Result<bakes::ProbeCube>;
    const u32 size = cube.face_size;
    if (device == nullptr) return R({prefilter_failure("no D3D12 device was given.")});
    if (size < 2 || !std::has_single_bit(size) || samples_per_texel == 0) {
        return R({prefilter_failure("a probe prefilter needs a power-of-two face of at least 2 and at least one sample (face "
                                    + std::to_string(size) + ", samples " + std::to_string(samples_per_texel) + ").")});
    }
    const std::size_t face_texels = static_cast<std::size_t>(size) * size * 4;
    for (const std::vector<u16>& face : cube.faces) {
        if (face.size() != face_texels) {
            return R({prefilter_failure("a captured face holds " + std::to_string(face.size()) + " halves, not "
                                        + std::to_string(face_texels) + ".")});
        }
    }
    const u32 mips = static_cast<u32>(std::bit_width(size));   // 256 -> 9, down to 1 x 1
    const u32 out_mips = mips - 1;
    const u32 source_subresources = 6 * mips;
    const u32 dest_subresources = 6 * out_mips;

    Com<ID3D12CommandQueue>&                             queue = gpu_->queue;
    Com<ID3D12CommandAllocator>&                         allocator = gpu_->allocator;
    Com<ID3D12GraphicsCommandList>&                      list = gpu_->list;
    Com<ID3D12Fence>&                                    fence = gpu_->fence;
    Com<ID3D12RootSignature>&                            root = gpu_->root;
    Com<ID3D12PipelineState>&                            pso = gpu_->pso;
    const std::unique_ptr<void, decltype(&CloseHandle)>& event = gpu_->event;
    const std::shared_ptr<RunObjects>                    objects = std::make_shared<RunObjects>();
    Tracked &source = objects->source, &dest = objects->dest, &upload = objects->upload, &readback = objects->readback;
    Com<ID3D12DescriptorHeap>& heap = objects->heap;
    HRESULT                    hr = S_OK;

    D3D12_RESOURCE_DESC source_desc = dx::texture2d_desc(kCubeFormat, size, size, D3D12_RESOURCE_FLAG_NONE);
    source_desc.DepthOrArraySize = 6;
    source_desc.MipLevels = static_cast<UINT16>(mips);
    D3D12_RESOURCE_DESC dest_desc =
        dx::texture2d_desc(kCubeFormat, size / 2, size / 2, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    dest_desc.DepthOrArraySize = 6;
    dest_desc.MipLevels = static_cast<UINT16>(out_mips);

    std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> source_layout(source_subresources), dest_layout(dest_subresources);
    std::vector<UINT> source_rows(source_subresources), dest_rows(dest_subresources);
    std::vector<UINT64> source_row_bytes(source_subresources), dest_row_bytes(dest_subresources);
    UINT64 upload_bytes = 0, readback_bytes = 0;
    device->GetCopyableFootprints(&source_desc, 0, source_subresources, 0, source_layout.data(), source_rows.data(),
                                  source_row_bytes.data(), &upload_bytes);
    device->GetCopyableFootprints(&dest_desc, 0, dest_subresources, 0, dest_layout.data(), dest_rows.data(),
                                  dest_row_bytes.data(), &readback_bytes);

    hr = dx::create_committed(device, D3D12_HEAP_TYPE_DEFAULT, source_desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, source);
    if (SUCCEEDED(hr)) {
        hr = dx::create_committed(device, D3D12_HEAP_TYPE_DEFAULT, dest_desc, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                  nullptr, dest);
    }
    if (SUCCEEDED(hr)) {
        hr = dx::create_committed(device, D3D12_HEAP_TYPE_UPLOAD, dx::buffer_desc(upload_bytes, D3D12_RESOURCE_FLAG_NONE),
                                  D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, upload);
    }
    if (SUCCEEDED(hr)) {
        hr = dx::create_committed(device, D3D12_HEAP_TYPE_READBACK,
                                  dx::buffer_desc(readback_bytes, D3D12_RESOURCE_FLAG_NONE), D3D12_RESOURCE_STATE_COPY_DEST,
                                  nullptr, readback);
    }
    if (FAILED(hr)) return R({prefilter_hr("Creating the prefilter textures", hr)});

    u8* mapped = nullptr;
    hr = upload.get()->Map(0, nullptr, reinterpret_cast<void**>(&mapped));
    if (FAILED(hr)) return R({prefilter_hr("Mapping the prefilter upload", hr)});
    for (u32 f = 0; f < 6; ++f) {
        const std::vector<std::vector<u16>> chain = box_chain(cube.faces[f], size, mips);
        for (u32 m = 0; m < mips; ++m) {
            const D3D12_PLACED_SUBRESOURCE_FOOTPRINT& at = source_layout[f * mips + m];
            const std::size_t row = static_cast<std::size_t>(size >> m) * kTexelBytes;
            for (u32 y = 0; y < source_rows[f * mips + m]; ++y) {
                std::memcpy(mapped + at.Offset + static_cast<std::size_t>(y) * at.Footprint.RowPitch,
                            reinterpret_cast<const u8*>(chain[m].data()) + y * row, row);
            }
        }
    }
    upload.get()->Unmap(0, nullptr);

    D3D12_DESCRIPTOR_HEAP_DESC heap_desc{};
    heap_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    heap_desc.NumDescriptors = 1 + out_mips;
    heap_desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    hr = device->CreateDescriptorHeap(&heap_desc, IID_PPV_ARGS(heap.put()));
    if (FAILED(hr)) return R({prefilter_hr("Creating the prefilter descriptors", hr)});
    const UINT stride = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    D3D12_CPU_DESCRIPTOR_HANDLE cpu = heap->GetCPUDescriptorHandleForHeapStart();
    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.Format = kCubeFormat;
    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBE;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.TextureCube.MipLevels = mips;
    device->CreateShaderResourceView(source.get(), &srv, cpu);
    for (u32 k = 0; k < out_mips; ++k) {
        D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
        uav.Format = kCubeFormat;
        uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2DARRAY;
        uav.Texture2DArray.MipSlice = k;
        uav.Texture2DArray.ArraySize = 6;
        device->CreateUnorderedAccessView(dest.get(), nullptr, &uav, {cpu.ptr + static_cast<SIZE_T>(1 + k) * stride});
    }

    ID3D12GraphicsCommandList* l = list.get();
    // One dispatch per submission: the GPU preempts compute only between dispatches.
    u64& fence_value = gpu_->fence_value;   // the fence lives for the bake: values keep rising across runs
    const auto run = [&]() -> std::optional<Diagnostic> {
        HRESULT run_hr = l->Close();
        if (FAILED(run_hr)) return prefilter_hr("Closing the prefilter commands", run_hr);
        ID3D12CommandList* lists[] = {l};
        const auto submitted = std::chrono::steady_clock::now();
        d3d12_trace_submit(queue.get(), "prefilter", fence_value + 1);
        queue->ExecuteCommandLists(1, lists);
        run_hr = queue->Signal(fence.get(), ++fence_value);
        if (FAILED(run_hr)) {
            // The list was submitted: its objects are kept until the device is gone (the only way Signal fails).
            gpu_->stalled = true;
            echo::gpusafe::GpuParking::instance().park("a probe prefilter dispatch", echo::gpusafe::fence_progress(fence.get()),
                                                       fence_value, objects);
            return prefilter_hr("Signalling the prefilter", run_hr);
        }
        if (std::optional<Diagnostic> stalled = wait_bounded(device, fence.get(), fence_value, event.get())) {
            gpu_->stalled = true;
            echo::gpusafe::GpuParking::instance().park("a probe prefilter dispatch", echo::gpusafe::fence_progress(fence.get()),
                                                       fence_value, objects);
            return stalled;
        }
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - submitted).count();
        max_dispatch_ms_ = std::max(max_dispatch_ms_, ms);
        pace_.finished(ms);
        run_hr = allocator->Reset();
        if (SUCCEEDED(run_hr)) run_hr = l->Reset(allocator.get(), nullptr);
        if (FAILED(run_hr)) return prefilter_hr("Resetting the prefilter commands", run_hr);
        return std::nullopt;
    };
    for (u32 i = 0; i < source_subresources; ++i) {
        D3D12_TEXTURE_COPY_LOCATION dst{source.get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
        dst.SubresourceIndex = i;
        D3D12_TEXTURE_COPY_LOCATION src{upload.get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
        src.PlacedFootprint = source_layout[i];
        l->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    }
    source.barrier(l, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    if (std::optional<Diagnostic> failed = run()) return R({*failed});
    ID3D12DescriptorHeap* heaps[] = {heap.get()};
    const D3D12_GPU_DESCRIPTOR_HANDLE gpu = heap->GetGPUDescriptorHandleForHeapStart();
    for (u32 k = 0; k < out_mips; ++k) {
        const u32 out_size = size >> (k + 1);
        const f32 roughness = probe_mip_roughness(k + 1, out_mips);
        const f32 alpha = roughness * roughness;
        for (u32 face = 0; face < 6; ++face) {
            const u32 groups = (out_size + 7) / 8;
            for (u32 row = 0; row < groups;) {
                const u32 rows = std::min(std::max(groups / pace_.strips(), 1u), groups - row);
                const u32 constants[6] = {out_size, std::bit_cast<u32>(alpha), samples_per_texel, size, face, row * 8};
                l->SetDescriptorHeaps(1, heaps);
                l->SetComputeRootSignature(root.get());
                l->SetPipelineState(pso.get());
                l->SetComputeRootDescriptorTable(1, gpu);
                l->SetComputeRoot32BitConstants(0, 6, constants, 0);
                l->SetComputeRootDescriptorTable(2, {gpu.ptr + static_cast<UINT64>(1 + k) * stride});
                l->Dispatch(groups, rows, 1);
                if (std::optional<Diagnostic> failed = run()) return R({*failed});
                row += rows;
            }
        }
    }
    dest.barrier(l, D3D12_RESOURCE_STATE_COPY_SOURCE);
    for (u32 i = 0; i < dest_subresources; ++i) {
        D3D12_TEXTURE_COPY_LOCATION dst{readback.get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
        dst.PlacedFootprint = dest_layout[i];
        D3D12_TEXTURE_COPY_LOCATION src{dest.get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
        src.SubresourceIndex = i;
        l->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    }
    if (std::optional<Diagnostic> failed = run()) return R({*failed});

    bakes::ProbeCube out;
    out.face_size = size;
    out.mips = mips;
    hr = readback.get()->Map(0, nullptr, reinterpret_cast<void**>(&mapped));
    if (FAILED(hr)) return R({prefilter_hr("Mapping the prefilter readback", hr)});
    for (u32 f = 0; f < 6; ++f) {
        std::vector<u16>& chain = out.faces[f];
        chain = cube.faces[f];
        for (u32 k = 0; k < out_mips; ++k) {
            const D3D12_PLACED_SUBRESOURCE_FOOTPRINT& at = dest_layout[f * out_mips + k];
            const std::size_t row = static_cast<std::size_t>(size >> (k + 1)) * kTexelBytes;
            const std::size_t first = chain.size();
            chain.resize(first + row / 2 * dest_rows[f * out_mips + k]);
            for (u32 y = 0; y < dest_rows[f * out_mips + k]; ++y) {
                std::memcpy(reinterpret_cast<u8*>(chain.data() + first) + y * row,
                            mapped + at.Offset + static_cast<std::size_t>(y) * at.Footprint.RowPitch, row);
            }
        }
    }
    readback.get()->Unmap(0, nullptr);
    return R(std::move(out));
}

}  // namespace echo::render
