#include "internal/collision_pass.hpp"

#include <algorithm>
#include <cstring>

#include "gizmo_wire_ps.h"
#include "gizmo_wire_vs.h"

namespace echo::render {
namespace {

struct WireConstants {   // gizmo_wire.hlsl's cbuffer
    f32 view_proj[16];
    f32 eye[3];
    f32 fade_start;
    f32 fade_end;
    f32 pass_alpha;
};
constexpr UINT kConstantWords = sizeof(WireConstants) / 4;

// In D32_FLOAT units of 2^(exponent - 23): a relative pull of about 2.4e-4 (2.4 mm at 10 m), enough to win over the
// render mesh a collision face shares a plane with, too little to show collision through a real wall.
constexpr INT kDepthBias = 2048;
constexpr f32 kSlopeBias = 4.f;

}  // namespace

Status CollisionPass::create(ID3D12Device* device, DXGI_FORMAT target, DXGI_FORMAT depth, bool reverse_z) {
    Status status;
    device_ = device;
    D3D12_ROOT_PARAMETER constants{};
    constants.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    constants.Constants.Num32BitValues = kConstantWords;
    constants.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    D3D12_ROOT_SIGNATURE_DESC root_desc{};
    root_desc.NumParameters = 1;
    root_desc.pParameters = &constants;
    root_desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
    dx::Com<ID3DBlob> blob;
    dx::Com<ID3DBlob> error;
    HRESULT hr = D3D12SerializeRootSignature(&root_desc, D3D_ROOT_SIGNATURE_VERSION_1, blob.put(), error.put());
    if (SUCCEEDED(hr)) hr = device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(root_.put()));
    if (FAILED(hr)) {
        status.add(dx::hr_blocking("RND.COLLISION.ROOT", "the collision view root signature", hr));
        return status;
    }

    static constexpr D3D12_INPUT_ELEMENT_DESC kLayout[] = {
        {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
        {"COLOR", 0, DXGI_FORMAT_R8G8B8A8_UNORM, 0, 12, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
        {"FLAGS", 0, DXGI_FORMAT_R32_UINT, 0, 16, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
    };
    D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
    desc.pRootSignature = root_.get();
    desc.VS = {kGizmoWireVs, sizeof kGizmoWireVs};
    desc.PS = {kGizmoWirePs, sizeof kGizmoWirePs};
    desc.InputLayout = {kLayout, static_cast<UINT>(std::size(kLayout))};
    desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;   // a solver triangle blocks from both sides
    desc.RasterizerState.DepthClipEnable = TRUE;
    desc.RasterizerState.DepthBias = reverse_z ? kDepthBias : -kDepthBias;
    desc.RasterizerState.SlopeScaledDepthBias = reverse_z ? kSlopeBias : -kSlopeBias;
    D3D12_RENDER_TARGET_BLEND_DESC& blend = desc.BlendState.RenderTarget[0];
    blend.BlendEnable = TRUE;
    blend.SrcBlend = D3D12_BLEND_SRC_ALPHA;
    blend.DestBlend = D3D12_BLEND_INV_SRC_ALPHA;
    blend.BlendOp = D3D12_BLEND_OP_ADD;
    blend.SrcBlendAlpha = D3D12_BLEND_ZERO;
    blend.DestBlendAlpha = D3D12_BLEND_ONE;
    blend.BlendOpAlpha = D3D12_BLEND_OP_ADD;
    blend.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    desc.DepthStencilState.DepthEnable = TRUE;
    desc.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
    desc.DepthStencilState.DepthFunc = reverse_z ? D3D12_COMPARISON_FUNC_GREATER_EQUAL : D3D12_COMPARISON_FUNC_LESS_EQUAL;
    desc.SampleMask = UINT_MAX;
    desc.NumRenderTargets = 1;
    desc.RTVFormats[0] = target;
    desc.DSVFormat = depth;
    desc.SampleDesc.Count = 1;
    hr = dx::create_pipeline(device, "collision-fill", &desc, IID_PPV_ARGS(pso_fill_.put()));
    desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE;
    desc.RasterizerState.AntialiasedLineEnable = TRUE;
    if (SUCCEEDED(hr)) hr = dx::create_pipeline(device, "collision-wire", &desc, IID_PPV_ARGS(pso_wire_.put()));
    desc.DepthStencilState.DepthFunc = reverse_z ? D3D12_COMPARISON_FUNC_LESS : D3D12_COMPARISON_FUNC_GREATER;
    if (SUCCEEDED(hr)) hr = dx::create_pipeline(device, "collision-xray", &desc, IID_PPV_ARGS(pso_xray_.put()));
    if (FAILED(hr)) status.add(dx::hr_blocking("RND.COLLISION.PSO", "the collision view pipeline states", hr));
    return status;
}

void CollisionPass::set_view(std::shared_ptr<const CollisionView> view) {
    view_ = std::move(view);
    uploaded_ = false;
}

Status CollisionPass::record(ID3D12GraphicsCommandList* cl, bool draw, const Mat4& view_proj, Vec3 eye, Retired& retired,
                             u64 fence, Drawn& drawn) {
    Status status;
    drawn = {};
    if (!uploaded_) {
        uploaded_ = true;
        if (buffer_) retired.emplace_back(std::move(buffer_), fence);
        buffer_ = {};
        if (has_view()) {
            const std::size_t fill_bytes = view_->fill.size() * sizeof(GizmoWireVertex);
            const std::size_t wire_bytes = view_->wire.size() * sizeof(GizmoWireVertex);
            const UINT64      bytes = fill_bytes + wire_bytes;
            dx::Tracked       staging;
            u8*               mapped = nullptr;
            const D3D12_RANGE no_read{0, 0};
            HRESULT hr = dx::create_committed(device_, D3D12_HEAP_TYPE_UPLOAD, dx::buffer_desc(bytes, D3D12_RESOURCE_FLAG_NONE),
                                              D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, staging);
            if (SUCCEEDED(hr)) hr = staging.resource->Map(0, &no_read, reinterpret_cast<void**>(&mapped));
            if (SUCCEEDED(hr)) {
                std::memcpy(mapped, view_->fill.data(), fill_bytes);
                std::memcpy(mapped + fill_bytes, view_->wire.data(), wire_bytes);
                staging.resource->Unmap(0, nullptr);
                hr = dx::create_committed(device_, D3D12_HEAP_TYPE_DEFAULT, dx::buffer_desc(bytes, D3D12_RESOURCE_FLAG_NONE),
                                          D3D12_RESOURCE_STATE_COMMON, nullptr, buffer_);
            }
            if (FAILED(hr)) {
                buffer_ = {};
                status.add(dx::hr_blocking("RND.COLLISION.UPLOAD", "the collision view buffer", hr));
                return status;
            }
            buffer_.barrier(cl, D3D12_RESOURCE_STATE_COPY_DEST);
            cl->CopyBufferRegion(buffer_.get(), 0, staging.get(), 0, bytes);
            buffer_.barrier(cl, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
            retired.emplace_back(std::move(staging), fence);
        }
    }
    if (!draw || !buffer_ || !pso_fill_ || !pso_wire_ || !pso_xray_) return status;

    WireConstants constants{};
    std::memcpy(constants.view_proj, view_proj.m, sizeof constants.view_proj);
    constants.eye[0] = eye.x;
    constants.eye[1] = eye.y;
    constants.eye[2] = eye.z;
    constants.fade_end = 1.f;
    cl->SetGraphicsRootSignature(root_.get());
    const D3D12_GPU_VIRTUAL_ADDRESS base = buffer_.get()->GetGPUVirtualAddress();
    const auto draw_range = [&](ID3D12PipelineState* pso, D3D_PRIMITIVE_TOPOLOGY topology, UINT64 offset, u32 count, f32 alpha) {
        if (count == 0) return;
        constants.pass_alpha = alpha;
        cl->SetPipelineState(pso);
        cl->SetGraphicsRoot32BitConstants(0, kConstantWords, &constants, 0);
        cl->IASetPrimitiveTopology(topology);
        const D3D12_VERTEX_BUFFER_VIEW view{base + offset, count * static_cast<UINT>(sizeof(GizmoWireVertex)),
                                            static_cast<UINT>(sizeof(GizmoWireVertex))};
        cl->IASetVertexBuffers(0, 1, &view);
        cl->DrawInstanced(count, 1, 0, 0);
        ++drawn.draws;
        drawn.vertices += count;
    };
    const u32    fill = static_cast<u32>(view_->fill.size());
    const u32    wire = static_cast<u32>(view_->wire.size());
    const UINT64 wire_offset = static_cast<UINT64>(fill) * sizeof(GizmoWireVertex);
    draw_range(pso_fill_.get(), D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST, 0, fill, 1.f);
    draw_range(pso_wire_.get(), D3D_PRIMITIVE_TOPOLOGY_LINELIST, wire_offset, wire, 1.f);
    draw_range(pso_xray_.get(), D3D_PRIMITIVE_TOPOLOGY_LINELIST, wire_offset, std::min(view_->wire_xray, wire), kXrayAlpha);
    return status;
}

}  // namespace echo::render
