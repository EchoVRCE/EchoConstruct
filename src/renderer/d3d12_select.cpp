#include <echo/renderer/d3d12_select.hpp>
#include <echo/foundation/gpu_guard.hpp>

#include "internal/d3d12_util.hpp"

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <vector>

namespace echo::render {

namespace {

bool env_on(const char* name) {
    char*       value = nullptr;
    std::size_t size = 0;
    if (_dupenv_s(&value, &size, name) != 0 || value == nullptr) return false;
    const bool on = value[0] != '\0' && std::strcmp(value, "0") != 0;
    std::free(value);
    return on;
}

bool env_is(const char* name, const char* expected) {
    char*       value = nullptr;
    std::size_t size = 0;
    if (_dupenv_s(&value, &size, name) != 0 || value == nullptr) return false;
    const bool same = std::strcmp(value, expected) == 0;
    std::free(value);
    return same;
}

std::atomic<u64> g_errors{0};
std::atomic<u64> g_messages{0};
std::atomic<u64> g_submits{0};
std::atomic<u64> g_last_submit_fence{0};
std::atomic<u32> g_gbv_devices{0};
std::atomic<u32> g_unguarded_devices{0};
std::mutex       g_report_mutex;   // the viewport, capture and prefilter threads share one device's queue

const char* severity_name(D3D12_MESSAGE_SEVERITY severity) {
    switch (severity) {
    case D3D12_MESSAGE_SEVERITY_CORRUPTION: return "CORRUPTION";
    case D3D12_MESSAGE_SEVERITY_ERROR: return "ERROR";
    case D3D12_MESSAGE_SEVERITY_WARNING: return "WARNING";
    case D3D12_MESSAGE_SEVERITY_INFO: return "INFO";
    default: return "MESSAGE";
    }
}

}  // namespace

bool d3d12_use_warp() {
    static const bool warp = env_on("ECHO_D3D12_WARP");
    return warp;
}

bool d3d12_validate() {
    static const bool validate = env_on("ECHO_D3D12_VALIDATE");
    return validate;
}

// ECHO_D3D12_NO_GBV=1: the debug layer alone, to tell a GBV-patched shader's behaviour from the plain one's.
bool d3d12_gpu_based_validation() {
    char*       no_gbv = nullptr;
    std::size_t size = 0;
    const bool  off = _dupenv_s(&no_gbv, &size, "ECHO_D3D12_NO_GBV") == 0 && no_gbv != nullptr && std::strcmp(no_gbv, "1") == 0;
    std::free(no_gbv);
    return d3d12_validate() && !off;
}

unsigned pipeline_compile_workers(unsigned hardware_threads, bool gpu_based_validation) {
    // probe_crash_compile_policy_parallel's must-fail: validated compiles take the CPU's share, as before.
    if (gpu_based_validation && !env_is("ECHO_PROBECRASH_MUTANT", "parallel_gbv")) return 1;
    return std::clamp(hardware_threads / 4, 2u, 8u);
}

bool program_chunks_compile(bool gpu_based_validation) {
    // probe_crash_compile_policy_gbv_chunks's must-fail: validated runs compile the chunks, as before.
    return !gpu_based_validation || env_is("ECHO_PROBECRASH_MUTANT", "gbv_chunks");
}

bool d3d12_enable_validation() {
    if (!d3d12_validate()) return false;
    static const bool enabled = [] {
        dx::Com<ID3D12Debug1> debug;
        if (FAILED(D3D12GetDebugInterface(IID_PPV_ARGS(debug.put())))) {
            std::fprintf(stderr, "d3d12-validate: the debug layer is not installed (Graphics Tools optional feature)\n");
            return false;
        }
        debug->EnableDebugLayer();
        const bool gbv = d3d12_gpu_based_validation();
        debug->SetEnableGPUBasedValidation(gbv ? TRUE : FALSE);
        std::fprintf(stderr, "d3d12-validate: debug layer on, GPU-based validation %s\n", gbv ? "on" : "OFF");
        return true;
    }();
    return enabled;
}

long create_warp_device(IDXGIFactory4* factory, ID3D12Device** device) {
    dx::Com<IDXGIAdapter1> adapter;
    const HRESULT hr = factory->EnumWarpAdapter(IID_PPV_ARGS(adapter.put()));
    if (FAILED(hr)) return hr;
    const HRESULT created = D3D12CreateDevice(adapter.get(), D3D_FEATURE_LEVEL_12_0, __uuidof(ID3D12Device), reinterpret_cast<void**>(device));
    if (FAILED(created)) return created;
    if (!guard_validated_shaders(*device)) {
        (*device)->Release();
        *device = nullptr;
        return E_FAIL;
    }
    return created;
}

// The default GBV patch mode reports a bad access but still performs it, so a fault kills the process before
// the error is read back. Guarded mode skips the access and names it. Set before any pipeline is created.
bool guard_validated_shaders(ID3D12Device* device) {
    if (device == nullptr || !d3d12_validate()) return true;
    const bool gbv = d3d12_gpu_based_validation();
    if (gbv) ++g_gbv_devices;
    dx::Com<ID3D12DebugDevice1> debug;
    HRESULT hr = device->QueryInterface(IID_PPV_ARGS(debug.put()));
    if (SUCCEEDED(hr)) {
        D3D12_DEBUG_DEVICE_GPU_BASED_VALIDATION_SETTINGS settings{};
        settings.MaxMessagesPerCommandList = 256;
        settings.DefaultShaderPatchMode = D3D12_GPU_BASED_VALIDATION_SHADER_PATCH_MODE_GUARDED_VALIDATION;
        // Without front-loading the layer builds a pipeline's guarded copy on its first bind, inside SetPipelineState:
        // for the generic forward shader that ran for minutes in NVIDIA's compiler, where no compile is counted or timed.
        const bool front_load = gbv && !env_is("ECHO_PROBESAFE_MUTANT", "lazy_gbv");
        settings.PipelineStateCreateFlags = front_load
                                                ? D3D12_GPU_BASED_VALIDATION_PIPELINE_STATE_CREATE_FLAG_FRONT_LOAD_CREATE_GUARDED_VALIDATION_SHADERS
                                                : D3D12_GPU_BASED_VALIDATION_PIPELINE_STATE_CREATE_FLAG_NONE;
        // probe_safe_tests' must-fail for the refusal below: the setting is skipped, as if the layer had rejected it.
        hr = env_is("ECHO_PROBESAFE_MUTANT", "unguarded_gbv")
                 ? E_NOTIMPL
                 : debug->SetDebugParameter(D3D12_DEBUG_DEVICE_PARAMETER_GPU_BASED_VALIDATION_SETTINGS, &settings, sizeof settings);
    }
    D3D12_DEBUG_DEVICE_GPU_BASED_VALIDATION_SETTINGS applied{};
    const bool front_loaded = SUCCEEDED(hr)
                              && SUCCEEDED(debug->GetDebugParameter(D3D12_DEBUG_DEVICE_PARAMETER_GPU_BASED_VALIDATION_SETTINGS, &applied,
                                                                    sizeof applied))
                              && (applied.PipelineStateCreateFlags
                                  & D3D12_GPU_BASED_VALIDATION_PIPELINE_STATE_CREATE_FLAG_FRONT_LOAD_CREATE_GUARDED_VALIDATION_SHADERS) != 0;
    std::fprintf(stderr, "d3d12-validate: guarded shader patch mode %s (hr 0x%08lx)%s%s\n", SUCCEEDED(hr) ? "on" : "FAILED",
                 static_cast<unsigned long>(hr), gbv && FAILED(hr) ? "; the device is refused" : "",
                 !gbv || FAILED(hr) ? ""
                 : front_loaded     ? ", guarded shaders built at pipeline creation"
                                    : ", guarded shaders NOT front-loaded: each pipeline's first bind compiles them");
    if (gbv && FAILED(hr)) {
        ++g_unguarded_devices;
        return false;
    }
    return true;
}

bool d3d12_validated_shaders_guarded() { return g_gbv_devices.load() > 0 && g_unguarded_devices.load() == 0; }

u32 report_validation_messages(ID3D12Device* device) {
    if (device == nullptr) return 0;
    dx::Com<ID3D12InfoQueue> queue;
    if (FAILED(device->QueryInterface(IID_PPV_ARGS(queue.put())))) return 0;
    const std::lock_guard<std::mutex> lock(g_report_mutex);
    u32 errors = 0;
    const UINT64 stored = queue->GetNumStoredMessages();
    std::vector<u8> raw;
    for (UINT64 i = 0; i < stored; ++i) {
        SIZE_T bytes = 0;
        if (FAILED(queue->GetMessage(i, nullptr, &bytes)) || bytes == 0) continue;
        raw.resize(bytes);
        D3D12_MESSAGE* message = reinterpret_cast<D3D12_MESSAGE*>(raw.data());
        if (FAILED(queue->GetMessage(i, message, &bytes))) continue;
        const bool error = message->Severity == D3D12_MESSAGE_SEVERITY_CORRUPTION || message->Severity == D3D12_MESSAGE_SEVERITY_ERROR;
        errors += error ? 1u : 0u;
        ++g_messages;
        if (error || message->Severity == D3D12_MESSAGE_SEVERITY_WARNING) {
            std::fprintf(stderr, "d3d12-validate %s #%d: %.*s\n", severity_name(message->Severity), static_cast<int>(message->ID),
                         static_cast<int>(message->DescriptionByteLength), message->pDescription);
        }
    }
    queue->ClearStoredMessages();
    g_errors += errors;
    return errors;
}

namespace {
std::atomic<bool>                    g_gate_closed{false};
std::mutex                           g_gate_mutex;
std::vector<dx::Com<ID3D12Fence>> g_gate_fences;
}  // namespace

bool d3d12_close_test_gate() {
    if (!d3d12_use_warp()) return false;
    g_gate_closed = true;
    return true;
}

void d3d12_gate_queue(ID3D12CommandQueue* queue) {
    if (!g_gate_closed || queue == nullptr) return;
    dx::Com<ID3D12Device> device;
    dx::Com<ID3D12Fence>  gate;
    if (FAILED(queue->GetDevice(IID_PPV_ARGS(device.put()))) || FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(gate.put())))) return;
    queue->Wait(gate.get(), 1);
    const std::lock_guard<std::mutex> lock(g_gate_mutex);
    g_gate_fences.push_back(std::move(gate));
    std::fprintf(stderr, "d3d12-gate: a queue now waits on a fence nothing signals\n");
}

void d3d12_open_test_gate() {
    g_gate_closed = false;
    const std::lock_guard<std::mutex> lock(g_gate_mutex);
    for (dx::Com<ID3D12Fence>& gate : g_gate_fences) gate->Signal(1);
    g_gate_fences.clear();
}

void d3d12_trace_submit(ID3D12CommandQueue* queue, const char* what, u64 fence, u32 a, u32 b) {
    d3d12_gate_queue(queue);
    ++g_submits;
    echo::gpusafe::note_submit(what);
    g_last_submit_fence = fence;
    if (d3d12_validate() || d3d12_use_warp()) std::fprintf(stderr, "d3d12-submit %s fence %llu (%u, %u)\n", what, static_cast<unsigned long long>(fence), a, b);
}

u64 validation_errors_total() { return g_errors.load(); }
u64 validation_messages_total() { return g_messages.load(); }
u64 d3d12_submit_count() { return g_submits.load(); }
u64 d3d12_last_submit_fence() { return g_last_submit_fence.load(); }

}  // namespace echo::render
