#pragma once

// The DxrBaker's internals, shared by the files that implement it: gpu_baker.cpp (BK3: scene, G-buffer,
// scheduler) and the passes that run tiles on it (gi_pass.cpp, BK5b). Private to the renderer module.

#include "dxr_baker.hpp"

#include "../internal/d3d12_util.hpp"
#include "bake_watch.hpp"

#include <echo/foundation/gpu_guard.hpp>

#include <chrono>
#include <memory>
#include <tuple>
#include <cstring>
#include <functional>
#include <optional>
#include <unordered_map>
#include <utility>

namespace echo::render::bake {

using dx::Com;
using dx::Tracked;
using Clock = std::chrono::steady_clock;
namespace gpu = bakes::gpu;

inline double ms_since(Clock::time_point t0) { return std::chrono::duration<double, std::milli>(Clock::now() - t0).count(); }
inline Diagnostic failure(const std::string& what, HRESULT hr) {
    return Diagnostic{Severity::Blocking, "BAKE.FAILED", dx::hr_failed(what, hr) + ".",
                      "gpu-baker", std::nullopt};
}
inline Diagnostic refusal(std::string message) {
    return Diagnostic{Severity::Blocking, "BAKE.FAILED", std::move(message), "gpu-baker", std::nullopt};
}
inline std::vector<Diagnostic> diags(std::span<const Diagnostic> d) { return {d.begin(), d.end()}; }

template <class T>
Result<T> fail(Diagnostic d) {
    return Result<T>(std::vector<Diagnostic>{std::move(d)});
}

constexpr u64 align_up(u64 v, u64 a) { return (v + a - 1) / a * a; }

// Root parameter indices of TRACE_RS (bake_trace.hlsl).
enum TraceRoot : UINT {
    kTraceConstants = 0, kScene, kVertices, kIndices, kGeometries, kInstances, kTexels, kRays,
    kHits, kAccum, kPoints, kCounters
};

constexpr u32 kMaxDispatchThreads = 65535u * 64u;
constexpr u64 kBlasAlignment = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BYTE_ALIGNMENT;
constexpr u64 kBlasPoolBytes = 256ull << 20;
constexpr u64 kScratchBatchBytes = 64ull << 20;    // BLAS builds share scratch up to this, then barrier
constexpr u32 kMeasureRepeats = 8;                 // back-to-back dispatches per ray kind: ~10 ms of work
constexpr u64 kBlasTrianglesPerList = 1u << 20;
constexpr u32 kTilesInFlight = 4;                  // short tiles: enough queued work to hide the CPU turnaround
constexpr u32 kMeasureTimestamps = 2 * kTilesInFlight;   // [0, 2 x in flight): tiles; then 4 for measure
constexpr u32 kTimestampSlots = kMeasureTimestamps + 4;
struct Buffer {
    Com<ID3D12Resource> resource;
    u64 bytes{};
    D3D12_GPU_VIRTUAL_ADDRESS gpu() const { return resource->GetGPUVirtualAddress(); }
};

inline HRESULT make_buffer(ID3D12Device* device, D3D12_HEAP_TYPE heap, u64 bytes, D3D12_RESOURCE_FLAGS flags,
                    D3D12_RESOURCE_STATES state, Buffer& out) {
    const D3D12_HEAP_PROPERTIES props = dx::heap_props(heap);
    const D3D12_RESOURCE_DESC desc = dx::buffer_desc(std::max<u64>(bytes, 256), flags);
    out.resource.reset();
    out.bytes = 0;
    const HRESULT hr = device->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr,
                                                       IID_PPV_ARGS(out.resource.put()));
    if (SUCCEEDED(hr)) out.bytes = desc.Width;
    return hr;
}

// Keeps `out` when it is already big enough.
inline HRESULT ensure_buffer(ID3D12Device* device, D3D12_HEAP_TYPE heap, u64 bytes, D3D12_RESOURCE_FLAGS flags,
                      D3D12_RESOURCE_STATES state, Buffer& out) {
    if (out.resource && out.bytes >= bytes) return S_OK;
    return make_buffer(device, heap, bytes, flags, state, out);
}

inline HRESULT write_upload(Buffer& buffer, const void* data, u64 bytes) {
    void* mapped = nullptr;
    const D3D12_RANGE none{0, 0};
    const HRESULT hr = buffer.resource->Map(0, &none, &mapped);
    if (FAILED(hr)) return hr;
    std::memcpy(mapped, data, bytes);
    buffer.resource->Unmap(0, nullptr);
    return S_OK;
}

inline HRESULT read_back(Buffer& buffer, void* data, u64 bytes, u64 offset = 0) {
    void* mapped = nullptr;
    const D3D12_RANGE range{static_cast<SIZE_T>(offset), static_cast<SIZE_T>(offset + bytes)};
    const HRESULT hr = buffer.resource->Map(0, &range, &mapped);
    if (FAILED(hr)) return hr;
    std::memcpy(data, static_cast<const u8*>(mapped) + offset, bytes);
    const D3D12_RANGE written{0, 0};
    buffer.resource->Unmap(0, &written);
    return S_OK;
}

inline void buffer_barrier(ID3D12GraphicsCommandList* list, const Buffer& b, D3D12_RESOURCE_STATES before,
                    D3D12_RESOURCE_STATES after) {
    const D3D12_RESOURCE_BARRIER barrier = dx::transition(b.resource.get(), before, after);
    list->ResourceBarrier(1, &barrier);
}
inline void uav_barrier(ID3D12GraphicsCommandList* list) {
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    list->ResourceBarrier(1, &barrier);
}
// One bake queue. Every submission is timed with its own timestamps (record_submission), and every
// wait is bounded: a fence that stops advancing for kStallMs is a hung GPU, reported, never waited out.
struct Queue {
    static constexpr DWORD kWaitStepMs = 100;
    static constexpr double kStallMs = 3000.0;

    Com<ID3D12CommandQueue> queue;
    Com<ID3D12Fence> fence;
    u64 value{};
    HANDLE event{};
    Com<ID3D12CommandAllocator> allocators[kTilesInFlight];
    Com<ID3D12GraphicsCommandList4> list;
    Com<ID3D12QueryHeap> stamps;
    Buffer stamp_readback;
    double ticks_per_ms{};
    u32 slot{};
    u64 slot_value[kTilesInFlight]{};   // the fence value each slot's last list signals; 0 = timed already
    double slot_ms[kTilesInFlight]{};
    BakeMode slot_mode[kTilesInFlight]{};   // the mode the slot's list was planned under
    bool lost{}, fake_hung{};

    HRESULT create(ID3D12Device5* device, D3D12_COMMAND_LIST_TYPE type) {
        D3D12_COMMAND_QUEUE_DESC desc{};
        desc.Type = type;
        HRESULT hr = device->CreateCommandQueue(&desc, IID_PPV_ARGS(queue.put()));
        if (SUCCEEDED(hr)) hr = device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(fence.put()));
        for (auto& allocator : allocators)
            if (SUCCEEDED(hr)) hr = device->CreateCommandAllocator(type, IID_PPV_ARGS(allocator.put()));
        if (SUCCEEDED(hr))
            hr = device->CreateCommandList1(0, type, D3D12_COMMAND_LIST_FLAG_NONE, IID_PPV_ARGS(list.put()));
        D3D12_QUERY_HEAP_DESC query{};
        query.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
        query.Count = 2 * kTilesInFlight;
        if (SUCCEEDED(hr)) hr = device->CreateQueryHeap(&query, IID_PPV_ARGS(stamps.put()));
        if (SUCCEEDED(hr))
            hr = make_buffer(device, D3D12_HEAP_TYPE_READBACK, 2 * kTilesInFlight * sizeof(u64), D3D12_RESOURCE_FLAG_NONE,
                             D3D12_RESOURCE_STATE_COPY_DEST, stamp_readback);
        UINT64 frequency = 0;
        if (SUCCEEDED(hr)) hr = queue->GetTimestampFrequency(&frequency);
        ticks_per_ms = static_cast<double>(frequency) / 1000.0;
        event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        return SUCCEEDED(hr) && event == nullptr ? E_FAIL : hr;
    }
    HRESULT begin(u32 s) {
        if (lost) return DXGI_ERROR_DEVICE_HUNG;
        slot = s;
        HRESULT hr = allocators[s]->Reset();
        if (SUCCEEDED(hr)) hr = list->Reset(allocators[s].get(), nullptr);
        if (SUCCEEDED(hr)) list->EndQuery(stamps.get(), D3D12_QUERY_TYPE_TIMESTAMP, s * 2);
        return hr;
    }
    Result<u64> submit(BakeMode mode = current_bake_mode()) {
        list->EndQuery(stamps.get(), D3D12_QUERY_TYPE_TIMESTAMP, slot * 2 + 1);
        list->ResolveQueryData(stamps.get(), D3D12_QUERY_TYPE_TIMESTAMP, slot * 2, 2, stamp_readback.resource.get(),
                               slot * 2 * sizeof(u64));
        const HRESULT hr = list->Close();
        if (FAILED(hr)) return fail<u64>(failure("Closing the bake command list", hr));
        ID3D12CommandList* lists[] = {list.get()};
        queue->ExecuteCommandLists(1, lists);
        ++value;
        const BakeFault fault = take_submission_fault();
        if (fault == BakeFault::Removed) {
            Com<ID3D12Device5> device;
            if (SUCCEEDED(fence->GetDevice(IID_PPV_ARGS(device.put())))) device->RemoveDevice();
        }
        fake_hung |= fault == BakeFault::Hang;
        if (!fake_hung) queue->Signal(fence.get(), value);
        slot_value[slot] = value;
        slot_mode[slot] = mode;
        return value;
    }
    Status lose(const char* what) {
        lost = true;
        Com<ID3D12Device> device;
        fence->GetDevice(IID_PPV_ARGS(device.put()));
        return Status({Diagnostic{Severity::Blocking, "BAKE.GPU_LOST", gpu_failure_message(device.get(), what),
                                  "gpu-baker", std::nullopt}});
    }
    Status wait(u64 target) {
        if (lost) return Status({refusal("The bake's GPU queue was lost earlier in this bake.")});
        u64 completed = fence->GetCompletedValue();
        auto progressed = Clock::now();
        while (completed < target) {
            fence->SetEventOnCompletion(target, event);
            WaitForSingleObject(event, kWaitStepMs);
            const u64 now = fence->GetCompletedValue();
            if (now != completed) {
                completed = now;
                progressed = Clock::now();
            } else if (ms_since(progressed) > kStallMs) {
                echo::gpusafe::report_gave_up(echo::gpusafe::FenceWait::Stalled, completed, target, static_cast<ULONGLONG>(ms_since(progressed)));
                return lose("the GPU made no progress for 3 s");
            }
        }
        if (completed == UINT64_MAX) {
            echo::gpusafe::report_gave_up(echo::gpusafe::FenceWait::Lost, completed, target, 0);
            return lose("device removed");
        }
        for (u32 s = 0; s < kTilesInFlight; ++s) {
            if (slot_value[s] == 0 || slot_value[s] > completed) continue;
            u64 ticks[2]{};
            slot_ms[s] = SUCCEEDED(read_back(stamp_readback, ticks, sizeof ticks, s * 2 * sizeof(u64))) && ticks[1] > ticks[0]
                             ? static_cast<double>(ticks[1] - ticks[0]) / ticks_per_ms
                             : 0.0;
            slot_value[s] = 0;
            record_submission(slot_ms[s], slot_mode[s]);
        }
        return {};
    }
    Status finish() {
        Result<u64> submitted = submit();
        if (!submitted.ok()) return Status(diags(submitted.diagnostics()));
        return wait(submitted.value());
    }
    // finish() for a list that copies out of local upload buffers: when the wait gives up the copy may still read
    // them, so they stay alive until this queue's fence passes the submission.
    template <class... Staging>
    Status finish_keeping(Staging&... staging) {
        Status done = finish();
        if (!done.ok()) {
            echo::gpusafe::GpuParking::instance().park("the bake's upload buffers", echo::gpusafe::fence_progress(fence.get()), value,
                                                       std::make_shared<std::tuple<Staging...>>(std::move(staging)...));
        }
        return done;
    }
    void drain() {   // quiet: the failure that matters was reported by the wait that saw it
        if (!fence || event == nullptr || lost) return;
        if (fence->GetCompletedValue() == UINT64_MAX) lost = true;
        else wait(value);
    }
    ~Queue() {
        drain();
        if (event != nullptr) CloseHandle(event);
    }
};

struct BlasPool { Com<ID3D12Resource> resource; u64 used{}, bytes{}; };
struct Blas { D3D12_GPU_VIRTUAL_ADDRESS address{}; u32 vertex_count{}, index_count{}, geometry_count{}; };
struct MeshLayout { u32 vertex_base{}, index_base{}, geometry_base{}, geometry_count{}, triangles{}; };

// The GI pass's per-bake tables (gi_pass.cpp): materials, lights, the light tree and the hit textures.
struct GiScene {
    Com<ID3D12RootSignature> rs;
    Com<ID3D12PipelineState> pso;
    Buffer materials, lights, nodes, emitters, directional, texture_table, texture_texels;
    Buffer emissive_nodes, emissive_clusters, emissive_tris, emissive_lookup, vertex_colours, light_regions;
    u32 material_count{}, node_count{}, directional_count{}, flags{}, bounces{}, emissive_node_count{},
        emissive_cluster_count{};
    f32 ambient[3]{};
    f32 ambient_range{};
    f32 ground_ratio[3]{1.f, 1.f, 1.f};
    bool lights_bound{}, nodes_bound{}, emitters_bound{}, directional_bound{}, textures_bound{}, regions_bound{};
    EmissiveSampling emissive_sampling{EmissiveSampling::Mis};
    bool firefly_clamp{};
    bool ready{};
    Com<ID3D12RootSignature> tag_rs;   // the solver's source-tagged pass (run_gi_tag)
    Com<ID3D12PipelineState> tag_pso;
    Buffer tag, tag_readback;
};

// bake_transport.hlsli's BakeTransportConstants.
struct TransportConstants {
    u32 material_count, node_count, directional_count, flags;
    f32 ambient[3];
    u32 emissive_node_count;
    f32 ambient_range;
    f32 ambient_below[3];
};
static_assert(sizeof(TransportConstants) == 48);
inline constexpr u32 kTransportConstantWords = sizeof(TransportConstants) / 4;

// The transport the GI and volume passes run (gi_pass.cpp): the prepared scene's, with the emissive
// sampling mode applied.
TransportConstants transport_constants(const GiScene& gi, bool volume_probes);

// The volume pass's pipeline and per-volume light table (volume_pass.cpp).
struct VolumeState {
    Com<ID3D12RootSignature> rs;
    Com<ID3D12PipelineState> pso;
    Buffer volume_lights;
};

struct FitState {
    Com<ID3D12RootSignature> rs, samples_rs;
    Com<ID3D12PipelineState> pso, samples_pso;
    Buffer tables, sphere_tables, gi, vis, input, readback;
};

// Records one tile: sets the pipeline and bindings and fills the pass fields of the constants.
using TileRecorder = std::function<void(ID3D12GraphicsCommandList4*, gpu::TileConstants&)>;

// A point texel that no chart covers but charts border (build_gbuffer): fit_set gives it the mean of
// those neighbours (the ones whose centre a chart holds, if any), as stock's gutter dilation fills the
// texel (0, 0) its point meshes read.
struct PointFill { u32 texel{}; std::vector<u32> from; };

// An occluding placement's world bounds, the shell excepted: a light inside one is housed by it.
struct FixtureBox { f32 lo[3]{}; f32 hi[3]{}; f32 volume{}; u32 owner{}; };

// `lights` with each point or spot light's fixtures set: the owner rows of the (up to four) smallest boxes holding
// it. A lamp often sits inside its own small model and that inside a larger housing; both must let it out.
std::vector<gpu::Light> with_fixtures(std::span<const gpu::Light> lights, std::span<const FixtureBox> boxes);

struct DxrBaker::Impl {
    Com<ID3D12Device5> device;
    std::string adapter;
    bool conservative{};
    Queue direct, compute;

    Com<ID3D12RootSignature> trace_rs, gbuffer_rs, pack_rs, visibility_rs;
    Com<ID3D12PipelineState> trace_pso, primary_pso, secondary_pso, tile_pso, gbuffer_pso, pack_pso, visibility_pso;
    Buffer lights;                                // BK5a: the visibility pass's lights
    u32 light_count{};
    Com<ID3D12QueryHeap> timestamps;
    Buffer timestamp_readback;
    double ticks_per_ms{};
    Buffer dummy_srv, dummy_uav;

    Buffer vertices, indices, geometries, geometry_passes, instances, instance_descs, tlas, scratch;
    std::vector<MeshLayout> meshes;
    std::vector<TlasRow> rows;
    std::vector<FixtureBox> fixture_boxes;
    std::vector<BlasPool> pools;
    std::unordered_map<u64, Blas> blas;
    D3D12_GPU_VIRTUAL_ADDRESS placeholder_blas{};   // prepare_scene's never-hit row, for a level with nothing static

    Tracked targets[3];
    Tracked depth;
    Com<ID3D12DescriptorHeap> rtv_heap, dsv_heap, srv_heap;
    UINT rtv_stride{};
    Buffer texels, tris, texel_readback;
    Buffer point_samples, point_texels;   // this set's point-chart texels (bake_layout.hlsli)
    Buffer point_neighbourhoods;          // readback: the rasterised 3x3 around each point texel
    bool point_samples_bound{};
    std::vector<PointFill> point_fills;   // this set's; fit_set applies them
    u32 gbuffer_set{bakes::kNoIndex};
    u32 active_texels{kSetSize * kSetSize};      // the tile loop's texels: a set, or the probes set_probes gave

    Buffer accum, accum_readback, accum_upload;
    Buffer emitted, emitted_readback;        // the GI pass's emitter share (gpu::DirectAccum)
    Buffer rays, hits, hits_readback, points, counters, counters_zero, counters_readback;
    u32 sample_batch{1};
    u32 forced_batch{};                   // set_sample_batch: tests pin k
    u64 vram_cap{};                       // bytes the baker may commit; 0 = unknown
    GiScene gi;
    FitState fit;
    VolumeState volume;

    ~Impl() {   // drain before any member resource is released
        compute.drain();
        direct.drain();
    }

    void bind_trace(ID3D12GraphicsCommandList4* list, const gpu::TileConstants& constants,
                    D3D12_GPU_VIRTUAL_ADDRESS texel_srv, D3D12_GPU_VIRTUAL_ADDRESS ray_srv,
                    D3D12_GPU_VIRTUAL_ADDRESS hit_uav, D3D12_GPU_VIRTUAL_ADDRESS accum_uav,
                    D3D12_GPU_VIRTUAL_ADDRESS point_uav, D3D12_GPU_VIRTUAL_ADDRESS counter_uav) {
        const auto srv = [&](D3D12_GPU_VIRTUAL_ADDRESS a) { return a != 0 ? a : dummy_srv.gpu(); };
        const auto uav = [&](D3D12_GPU_VIRTUAL_ADDRESS a) { return a != 0 ? a : dummy_uav.gpu(); };
        list->SetComputeRootSignature(trace_rs.get());
        list->SetComputeRoot32BitConstants(kTraceConstants, 8, &constants, 0);
        list->SetComputeRootShaderResourceView(kScene, tlas.gpu());
        list->SetComputeRootShaderResourceView(kVertices, vertices.gpu());
        list->SetComputeRootShaderResourceView(kIndices, indices.gpu());
        list->SetComputeRootShaderResourceView(kGeometries, geometries.gpu());
        list->SetComputeRootShaderResourceView(kInstances, instances.gpu());
        list->SetComputeRootShaderResourceView(kTexels, srv(texel_srv));
        list->SetComputeRootShaderResourceView(kRays, srv(ray_srv));
        list->SetComputeRootUnorderedAccessView(kHits, uav(hit_uav));
        list->SetComputeRootUnorderedAccessView(kAccum, uav(accum_uav));
        list->SetComputeRootUnorderedAccessView(kPoints, uav(point_uav));
        list->SetComputeRootUnorderedAccessView(kCounters, uav(counter_uav));
    }

    // The tile loop every pass runs: TilePlanner shapes, the mode's budget and depth in flight, cancel
    // between tiles. `pass` names it in the bake log and in a failure message.
    Result<TileRun> run_tiles(const char* pass, u32 set, u32 samples, BakeProgress&, const std::atomic<bool>& cancel,
                              const TileRecorder& record);
    Status check_vram();
    GpuMemory committed() const;

    double timestamp_ms(u32 first) {
        u64 ticks[2]{};
        if (FAILED(read_back(timestamp_readback, ticks, sizeof ticks, first * sizeof(u64)))) return 0.0;
        return ticks[1] > ticks[0] ? static_cast<double>(ticks[1] - ticks[0]) / ticks_per_ms : 0.0;
    }

    // `still_needed` (this build's remaining BLAS bytes, this one included) sizes a new chunk, so a
    // level's first build takes one chunk of about its size.
    Result<D3D12_GPU_VIRTUAL_ADDRESS> allocate_blas(u64 bytes, u64 still_needed) {
        bytes = align_up(bytes, D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BYTE_ALIGNMENT);
        if (pools.empty() || pools.back().used + bytes > pools.back().bytes) {
            Buffer chunk;
            const u64 chunk_bytes = std::max(bytes, std::min(std::max(still_needed, u64{1} << 20), kBlasPoolBytes));
            const HRESULT hr = make_buffer(device.get(), D3D12_HEAP_TYPE_DEFAULT, chunk_bytes,
                                           D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                                           D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, chunk);
            if (FAILED(hr)) return fail<D3D12_GPU_VIRTUAL_ADDRESS>(failure("Allocating BLAS memory", hr));
            pools.push_back({std::move(chunk.resource), 0, chunk.bytes});
        }
        BlasPool& pool = pools.back();
        const D3D12_GPU_VIRTUAL_ADDRESS address = pool.resource->GetGPUVirtualAddress() + pool.used;
        pool.used += bytes;
        return address;
    }
};


}  // namespace echo::render::bake
