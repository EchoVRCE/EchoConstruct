#pragma once

#include <echo_contracts.hpp>

struct IDXGIFactory4;
struct ID3D12Device;
struct ID3D12CommandQueue;

namespace echo::render {

// ECHO_D3D12_WARP=1 puts every D3D12 device this process makes (viewport, capture, bake) on the WARP
// software adapter, so a capture can be exercised without touching the graphics card.
// ECHO_D3D12_VALIDATE=1 turns on the debug layer with GPU-based validation before the first device
// and prints every message the layer stores. Both are read once per process.
bool d3d12_use_warp();
bool d3d12_validate();

// Call before the process's first D3D12CreateDevice; a no-op unless ECHO_D3D12_VALIDATE is set.
// True once the layer is on: a validation run without it would report zero errors vacuously.
bool d3d12_enable_validation();

// The WARP device, or a failed HRESULT. The caller owns the returned reference.
long create_warp_device(IDXGIFactory4* factory, ID3D12Device** device);
// Under ECHO_D3D12_VALIDATE: GPU-based validation skips a bad shader access and reports it instead of performing it.
// Call on every new device, WARP or hardware, before its first pipeline. False when GPU-based validation is on but
// guarded mode could not be set: the device must not be used, since unguarded validation still performs the access.
bool guard_validated_shaders(ID3D12Device* device);
// True once at least one device ran with GPU-based validation and every such device took guarded mode.
bool d3d12_validated_shaders_guarded();

// Prints and clears every message stored on the device's info queue; returns how many were errors or
// corruption. Without the debug layer the device has no info queue and this returns 0.
u32 report_validation_messages(ID3D12Device* device);

// One stderr line per submission when ECHO_D3D12_VALIDATE is set: under WARP a faulting list takes the
// process down, and the last line names which submission it was.
void d3d12_trace_submit(ID3D12CommandQueue* queue, const char* what, u64 fence, u32 a = 0, u32 b = 0);

// probe_safe_tests' stalled-GPU switch, WARP only. While the gate is closed, every queue passed to d3d12_trace_submit
// (or d3d12_gate_queue) first waits on a fence nothing signals, so its later work never completes: a real hung queue.
// Opening the gate signals those fences and the queues run on. Closing refuses (false) on any other adapter.
bool d3d12_close_test_gate();
void d3d12_gate_queue(ID3D12CommandQueue* queue);
void d3d12_open_test_gate();

// Errors and corruption reported through report_validation_messages since the process started.
u64 validation_errors_total();
// ECHO_D3D12_VALIDATE set and ECHO_D3D12_NO_GBV not "1".
bool d3d12_gpu_based_validation();
// Worker threads for the preview's background pipeline compiles. Under GPU-based validation the driver also compiles a
// guarded copy of each shader, and a forward-shader program chunk's copy takes gigabytes inside its compiler: seven at
// once grew one process to 61 GB. So validated compiles run one at a time; otherwise a quarter of the CPU, 2 to 8.
unsigned pipeline_compile_workers(unsigned hardware_threads, bool gpu_based_validation);
// Whether the preview compiles program chunks. Under GPU-based validation one chunk's guarded copy alone, compiled by
// itself, passed 20 GB and 600 s in NVIDIA's compiler, so validated runs draw program batches with the generic forward
// shader (validated too) and compile no chunk.
bool program_chunks_compile(bool gpu_based_validation);
u64 validation_messages_total();
// Submissions that went through d3d12_trace_submit, and the fence value of the latest one: the heartbeat's witness.
u64 d3d12_submit_count();
u64 d3d12_last_submit_fence();

}  // namespace echo::render
