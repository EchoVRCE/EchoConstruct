#pragma once

#include <d3d12.h>
#include <wrl/client.h>

#include <echo_contracts.hpp>

namespace echo::ui {

// The first hardware adapter that makes a D3D12 device; the bakers refuse one without DXR 1.1.
Result<Microsoft::WRL::ComPtr<ID3D12Device>> bake_device();

}  // namespace echo::ui
