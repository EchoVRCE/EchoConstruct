#include "internal/gizmo_wire_pass.hpp"

#include <algorithm>
#include <cstring>

#include "gizmo_wire_ps.h"
#include "gizmo_wire_vs.h"

namespace echo::render {
namespace {

struct WireConstants {
    f32 view_proj[16];
    f32 eye[3];
    f32 fade_start;
    f32 fade_end;
    f32 pass_alpha;
};
constexpr UINT kConstantWords = sizeof(WireConstants) / 4;

}  // namespace

Status GizmoWirePass::create(ID3D12Device* device, DXGI_FORMAT target, DXGI_FORMAT depth, bool reverse_z) {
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
        status.add(dx::hr_blocking("RND.GIZMO_WIRE.ROOT", "the gizmo wire root signature", hr));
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
    desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE;
    desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    desc.RasterizerState.DepthClipEnable = TRUE;
    desc.RasterizerState.AntialiasedLineEnable = TRUE;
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
    hr = dx::create_pipeline(device, "gizmo-wire", &desc, IID_PPV_ARGS(pso_tested_.put()));
    desc.DepthStencilState.DepthFunc = reverse_z ? D3D12_COMPARISON_FUNC_LESS : D3D12_COMPARISON_FUNC_GREATER;
    if (SUCCEEDED(hr)) hr = dx::create_pipeline(device, "gizmo-wire-xray", &desc, IID_PPV_ARGS(pso_xray_.put()));
    if (FAILED(hr)) status.add(dx::hr_blocking("RND.GIZMO_WIRE.PSO", "the gizmo wire pipeline states", hr));
    return status;
}

void GizmoWirePass::set_list(GizmoWireList which, std::span<const GizmoWireVertex> vertices) {
    List& list = lists_[static_cast<std::size_t>(which)];
    const std::size_t segments = vertices.size() / 2;
    list.vertices.clear();
    list.vertices.reserve(segments * 2);
    for (const bool xray : {true, false}) {
        for (std::size_t s = 0; s < segments; ++s) {
            if (((vertices[2 * s].flags & kWireXray) != 0) != xray) continue;
            list.vertices.push_back(vertices[2 * s]);
            list.vertices.push_back(vertices[2 * s + 1]);
        }
        if (xray) list.xray_vertices = static_cast<u32>(list.vertices.size());
    }
    ++version_;
}

void GizmoWirePass::set_fade(f32 start_m, f32 end_m) {
    fade_start_ = start_m;
    fade_end_ = std::max(end_m, start_m);
}

Status GizmoWirePass::record(ID3D12GraphicsCommandList* cl, u32 slot_index, const Mat4& view_proj, Vec3 eye, Drawn& drawn) {
    Status status;
    drawn = {};
    if (empty() || !pso_tested_ || !pso_xray_ || slot_index >= kMaxSlots) return status;

    SlotBuffer&  slot = slots_[slot_index];
    const UINT64 bytes = (lists_[0].vertices.size() + lists_[1].vertices.size()) * sizeof(GizmoWireVertex);
    if (slot.version != version_) {
        if (bytes > slot.size) {
            const UINT64                size = std::max<UINT64>(bytes + bytes / 2, 64 * 1024);
            const D3D12_HEAP_PROPERTIES heap = dx::heap_props(D3D12_HEAP_TYPE_UPLOAD);
            const D3D12_RESOURCE_DESC   desc = dx::buffer_desc(size, D3D12_RESOURCE_FLAG_NONE);
            slot = {};
            HRESULT hr = device_->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_GENERIC_READ,
                                                          nullptr, IID_PPV_ARGS(slot.buffer.put()));
            const D3D12_RANGE no_read{0, 0};
            if (SUCCEEDED(hr)) hr = slot.buffer->Map(0, &no_read, reinterpret_cast<void**>(&slot.cpu));
            if (FAILED(hr)) {
                slot = {};
                status.add(dx::hr_blocking("RND.GIZMO_WIRE.UPLOAD", "the gizmo wire buffer", hr));
                return status;
            }
            slot.size = size;
        }
        std::size_t at = 0;
        for (const List& list : lists_) {
            std::memcpy(slot.cpu + at, list.vertices.data(), list.vertices.size() * sizeof(GizmoWireVertex));
            at += list.vertices.size() * sizeof(GizmoWireVertex);
        }
        slot.version = version_;
    }

    WireConstants constants{};
    std::memcpy(constants.view_proj, view_proj.m, sizeof constants.view_proj);
    constants.eye[0] = eye.x;
    constants.eye[1] = eye.y;
    constants.eye[2] = eye.z;
    constants.fade_start = fade_start_;
    constants.fade_end = fade_end_;
    cl->SetGraphicsRootSignature(root_.get());
    cl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_LINELIST);
    const D3D12_GPU_VIRTUAL_ADDRESS base = slot.buffer->GetGPUVirtualAddress();
    for (const bool xray : {false, true}) {
        constants.pass_alpha = xray ? kXrayAlpha : 1.f;
        cl->SetPipelineState(xray ? pso_xray_.get() : pso_tested_.get());
        cl->SetGraphicsRoot32BitConstants(0, kConstantWords, &constants, 0);
        UINT64 offset = 0;
        for (const List& list : lists_) {
            const u32 count = xray ? list.xray_vertices : static_cast<u32>(list.vertices.size());
            if (count > 0) {
                const D3D12_VERTEX_BUFFER_VIEW view{base + offset, count * static_cast<UINT>(sizeof(GizmoWireVertex)),
                                                    static_cast<UINT>(sizeof(GizmoWireVertex))};
                cl->IASetVertexBuffers(0, 1, &view);
                cl->DrawInstanced(count, 1, 0, 0);
                ++drawn.draws;
                drawn.vertices += count;
            }
            offset += list.vertices.size() * sizeof(GizmoWireVertex);
        }
    }
    return status;
}

}  // namespace echo::render
