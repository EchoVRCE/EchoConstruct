#pragma once
// C-R1 (WAVE6 4.2 S0; W6-RENDER implements it in app_main.cpp).
namespace echo::shell {

struct Shell;

// Recreates the whole GPU chain (device, swapchain, SRV heap, fence, the ImGui DX12 backend), then calls
// Preview::rebuild; render::gpu_generation() rises by one when it completes. `where` names the caller for the log.
// Stub: returns false, so a lost device keeps the old behaviour (the reset notice and a restart).
bool rebuild_gpu(Shell&, const char* where);

}  // namespace echo::shell
