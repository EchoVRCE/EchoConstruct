#pragma once

// D3D12 plumbing, private to the renderer module. Nothing here appears in a public header: the only
// file in this module that names a graphics API is the one that includes this.
//
// ★ WHY THIS IS HAND-ROLLED. `d3dx12.h` is not part of the Windows SDK — it ships with the
//   DirectX-Headers package — and `third_party/pins.tsv` has nothing vendored. Every descriptor
//   below is therefore filled explicitly. That is a few more lines and one fewer dependency, and it
//   keeps the barrier and heap code readable at the point where the frame graph will get harder.

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <d3d12.h>
#include <d3d12sdklayers.h>
#include <dxgi1_6.h>

#include <chrono>
#include <cstdio>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

#include <echo_contracts.hpp>
#include <echo/foundation/error_text.hpp>
#include <echo/foundation/gpu_guard.hpp>
#include <echo/foundation/work_counters.hpp>

#pragma comment(lib, "d3d12.lib")
#pragma comment(lib, "dxgi.lib")

namespace echo::render::dx {

// A minimal owning COM pointer. `wrl/client.h` would do, but this is twenty lines, has no
// conversion operators to be surprised by, and keeps the module's include set to what it uses.
template <class T>
class Com {
public:
    Com() = default;
    ~Com() { reset(); }
    Com(const Com&) = delete;
    Com& operator=(const Com&) = delete;
    Com(Com&& other) noexcept : ptr_(std::exchange(other.ptr_, nullptr)) {}
    Com& operator=(Com&& other) noexcept {
        if (this != &other) {
            reset();
            ptr_ = std::exchange(other.ptr_, nullptr);
        }
        return *this;
    }

    T*  get() const noexcept { return ptr_; }
    T*  operator->() const noexcept { return ptr_; }
    explicit operator bool() const noexcept { return ptr_ != nullptr; }
    T** put() noexcept { reset(); return &ptr_; }
    void** put_void() noexcept { reset(); return reinterpret_cast<void**>(&ptr_); }
    void reset() noexcept {
        if (ptr_ != nullptr) {
            ptr_->Release();
            ptr_ = nullptr;
        }
    }

private:
    T* ptr_{};
};

// Every pipeline creation outside the compiler's workers goes through here, so the heartbeat counts it as compiling
// and its time is logged: with guarded GBV front-loaded, one creation can spend minutes in the driver's compiler.
template <class Device, class Desc>
HRESULT create_pipeline(const Device& device, const char* name, const Desc* desc, REFIID riid, void** out) {
    gpusafe::Progress& progress = gpusafe::progress();
    ++progress.pso_submitted;
    ++progress.pso_compiling;
    const auto started = std::chrono::steady_clock::now();
    HRESULT    hr;
    if constexpr (std::is_same_v<Desc, D3D12_COMPUTE_PIPELINE_STATE_DESC>) {
        hr = device->CreateComputePipelineState(desc, riid, out);
    } else {
        static_assert(std::is_same_v<Desc, D3D12_GRAPHICS_PIPELINE_STATE_DESC>);
        hr = device->CreateGraphicsPipelineState(desc, riid, out);
    }
    --progress.pso_compiling;
    ++progress.pso_finished;
    std::fprintf(stderr, "pso-compile: %s pipeline (synchronous) %s in %.0f ms\n", name, SUCCEEDED(hr) ? "compiled" : "FAILED",
                 std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count());
    std::fflush(stderr);
    return hr;
}

inline Diagnostic blocking(std::string code, std::string message) {
    return Diagnostic{Severity::Blocking, std::move(code), std::move(message), "preview-renderer",
                      std::nullopt};
}

// An HRESULT in words for a message the user reads (FWR-82, FWR-83, FWR-86); the code is noted for the editor's log.
inline std::string hr_words(std::string_view context, HRESULT hr) { return echo::foundation::cause_text(context, hr); }
inline std::string hr_failed(std::string_view what, HRESULT hr) { return echo::foundation::failure_text(what, hr); }

inline Diagnostic hr_blocking(std::string code, std::string what, HRESULT hr) {
    return blocking(std::move(code), hr_failed(what, hr)
                                         + ". The preview viewport cannot start; the rest of the "
                                           "editor is unaffected.");
}

// ── Resource descriptors, filled explicitly ─────────────────────────────────────────────────────
inline D3D12_HEAP_PROPERTIES heap_props(D3D12_HEAP_TYPE type) noexcept {
    D3D12_HEAP_PROPERTIES props{};
    props.Type = type;
    props.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_UNKNOWN;
    props.MemoryPoolPreference = D3D12_MEMORY_POOL_UNKNOWN;
    props.CreationNodeMask = 1;
    props.VisibleNodeMask = 1;
    return props;
}

inline D3D12_RESOURCE_DESC buffer_desc(UINT64 bytes, D3D12_RESOURCE_FLAGS flags) noexcept {
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Alignment = 0;
    desc.Width = bytes;
    desc.Height = 1;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.Format = DXGI_FORMAT_UNKNOWN;
    desc.SampleDesc.Count = 1;
    desc.SampleDesc.Quality = 0;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    desc.Flags = flags;
    return desc;
}

inline D3D12_RESOURCE_DESC texture2d_desc(DXGI_FORMAT format, UINT width, UINT height,
                                          D3D12_RESOURCE_FLAGS flags) noexcept {
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Alignment = 0;
    desc.Width = width;
    desc.Height = height;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.Format = format;
    desc.SampleDesc.Count = 1;
    desc.SampleDesc.Quality = 0;
    desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    desc.Flags = flags;
    return desc;
}

inline D3D12_RESOURCE_BARRIER transition(ID3D12Resource* resource, D3D12_RESOURCE_STATES before,
                                         D3D12_RESOURCE_STATES after) noexcept {
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
    barrier.Transition.pResource = resource;
    barrier.Transition.StateBefore = before;
    barrier.Transition.StateAfter = after;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    return barrier;
}

// A GPU-local resource whose current state travels with it, so a barrier is never emitted from a
// state the resource is not actually in. Getting that wrong is silent on one driver and a device
// removal on the next.
struct Tracked {
    Com<ID3D12Resource>   resource;
    D3D12_RESOURCE_STATES state{D3D12_RESOURCE_STATE_COMMON};

    ID3D12Resource* get() const noexcept { return resource.get(); }
    explicit operator bool() const noexcept { return static_cast<bool>(resource); }

    void barrier(ID3D12GraphicsCommandList* list, D3D12_RESOURCE_STATES next) {
        if (state == next || resource.get() == nullptr) return;
        const D3D12_RESOURCE_BARRIER b = transition(resource.get(), state, next);
        list->ResourceBarrier(1, &b);
        state = next;
    }
};

inline HRESULT create_committed(ID3D12Device* device, D3D12_HEAP_TYPE heap,
                                const D3D12_RESOURCE_DESC& desc, D3D12_RESOURCE_STATES state,
                                const D3D12_CLEAR_VALUE* clear, Tracked& out) {
    const D3D12_HEAP_PROPERTIES props = heap_props(heap);
    out.resource.reset();
    const HRESULT hr = device->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &desc, state,
                                                       clear, IID_PPV_ARGS(out.resource.put()));
    out.state = state;
    return hr;
}

}  // namespace echo::render::dx
