#pragma once
// UI_GIZMOS G3: the gizmo wire lists and the pass that draws them over the resolved frame. Each list is drawn
// depth-tested, then its kWireXray segments again where the scene hides them, at 0.35 alpha: four draws at most.
#include <array>
#include <span>
#include <vector>

#include <echo/renderer/camera.hpp>
#include <echo/renderer/preview.hpp>

#include "d3d12_util.hpp"

namespace echo::render {

class GizmoWirePass {
public:
    static constexpr u32 kMaxSlots = 4;
    static constexpr f32 kXrayAlpha = 0.35f;

    Status create(ID3D12Device*, DXGI_FORMAT target, DXGI_FORMAT depth, bool reverse_z);
    void   set_list(GizmoWireList, std::span<const GizmoWireVertex>);
    void   set_fade(f32 start_m, f32 end_m);
    bool   empty() const noexcept { return lists_[0].vertices.empty() && lists_[1].vertices.empty(); }

    struct Drawn {
        u32 draws{};
        u32 vertices{};
    };
    // The target, the scene depth, the viewport and the scissor are bound. `slot` is a frame slot whose earlier
    // GPU work has completed, so its upload buffer can be rewritten or replaced.
    Status record(ID3D12GraphicsCommandList*, u32 slot, const Mat4& view_proj, Vec3 eye, Drawn& drawn);

private:
    struct List {
        std::vector<GizmoWireVertex> vertices;   // x-ray segments first
        u32                          xray_vertices{};
    };
    struct SlotBuffer {
        dx::Com<ID3D12Resource> buffer;
        u8*                     cpu{};
        UINT64                  size{};
        u64                     version{};
    };

    ID3D12Device*                     device_{};
    dx::Com<ID3D12RootSignature>      root_;
    dx::Com<ID3D12PipelineState>      pso_tested_;
    dx::Com<ID3D12PipelineState>      pso_xray_;
    std::array<List, 2>               lists_;
    std::array<SlotBuffer, kMaxSlots> slots_;
    u64                               version_{1};
    f32                               fade_start_{60.f};
    f32                               fade_end_{200.f};
};

}  // namespace echo::render
