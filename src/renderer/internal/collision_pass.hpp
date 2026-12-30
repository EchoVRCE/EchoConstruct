#pragma once
// COLLVIS: the View > Collision pass. Draws a CollisionView over the resolved frame with the frame's own camera and
// depth: the fill double-sided and depth-biased toward the eye, the wire over it, and the leading x-ray wire again,
// faint, where the scene hides it. The geometry lives in one default-heap buffer, uploaded once per view.
#include <memory>
#include <utility>
#include <vector>

#include <echo/renderer/camera.hpp>
#include <echo/renderer/preview.hpp>

#include "d3d12_util.hpp"

namespace echo::render {

class CollisionPass {
public:
    static constexpr f32 kXrayAlpha = 0.3f;
    using Retired = std::vector<std::pair<dx::Tracked, u64>>;

    Status create(ID3D12Device*, DXGI_FORMAT target, DXGI_FORMAT depth, bool reverse_z);
    void   set_view(std::shared_ptr<const CollisionView> view);
    bool   has_view() const noexcept { return view_ != nullptr && (!view_->fill.empty() || !view_->wire.empty()); }

    struct Drawn {
        u32 draws{};
        u32 vertices{};
    };
    // Uploads a view set since the last call, or frees a cleared one, retiring what frames in flight may still read
    // at `fence`. Then, when `draw`, draws: the target, the scene depth, the viewport and the scissor are bound.
    Status record(ID3D12GraphicsCommandList*, bool draw, const Mat4& view_proj, Vec3 eye, Retired& retired, u64 fence,
                  Drawn& drawn);

private:
    ID3D12Device*                        device_{};
    dx::Com<ID3D12RootSignature>         root_;
    dx::Com<ID3D12PipelineState>         pso_fill_;
    dx::Com<ID3D12PipelineState>         pso_wire_;
    dx::Com<ID3D12PipelineState>         pso_xray_;
    std::shared_ptr<const CollisionView> view_;
    bool                                 uploaded_{true};
    dx::Tracked                          buffer_;
};

}  // namespace echo::render
