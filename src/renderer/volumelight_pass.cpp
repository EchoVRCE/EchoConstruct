#include "internal/volumelight_pass.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>

#include "volumelight_inside_ps.h"
#include "volumelight_inside_vs.h"
#include "volumelight_near_ps.h"
#include "volumelight_near_vs.h"
#include "volumelight_outside_ps.h"
#include "volumelight_outside_vs.h"

namespace echo::render {
namespace {

struct VolumeLightConstants {
    f32 view_rows[4][4];
    f32 proj_rows[4][4];
    f32 eye[3];
    f32 near_radius;
    f32 depth_ab[2];
};
constexpr UINT kConstantWords = sizeof(VolumeLightConstants) / 4;
constexpr UINT kRecordBytes = kVolumeLightRecordFloats * sizeof(f32);

// Face corner loops in the shader's plane order (volumelight.hlsl kVlFaceCorners).
constexpr u8 kFaces[6][4] = {{0, 1, 2, 3}, {4, 5, 6, 7}, {0, 1, 5, 4}, {1, 2, 6, 5}, {2, 3, 7, 6}, {3, 0, 4, 7}};

// The stock fade slope: 1 / (start - end), or the engine's stand-in when the band is degenerate.
f32 fade_slope(f32 start, f32 end, f32 degenerate) {
    const f32 span = start - end;
    return std::fabs(span) <= 4.8e-7f ? degenerate : 1.f / span;
}

}  // namespace

std::array<f32, kVolumeLightRecordFloats> volumelight_record(const codecs::VolumetricLight& v) {
    std::array<f32, kVolumeLightRecordFloats> r{};
    const auto put3 = [&](std::size_t at, Vec3 p, f32 w) {
        r[at] = p.x;
        r[at + 1] = p.y;
        r[at + 2] = p.z;
        r[at + 3] = w;
    };
    for (std::size_t i = 0; i < 4; ++i) {
        r[i * 5] = 1.f;        // k_light_transform
        r[20 + i * 5] = 1.f;   // k_lsproj
    }
    r[17] = 1.f;               // k_ls_shadowscale
    put3(36, v.position, v.near_offset);
    put3(40, v.forward, std::max(v.far_offset, v.near_offset));
    put3(48, v.left, v.left_slope);
    put3(52, v.right, v.right_slope);
    r[57] = v.slices;
    r[62] = v.atten_factor;
    r[65] = v.offset_start;
    r[67] = v.proximity_intensity;
    put3(68, v.position, v.distant_intensity);
    const Vec3 fade_end = v.fade_type == 1 ? Vec3{v.position.x, v.position.y + 1e-4f, v.position.z}
                                           : vec3_add(v.position, vec3_scale(v.forward, 0.5f));
    const f32 near_slope = fade_slope(v.proximity_start, v.proximity_end, 1e5f);
    const f32 far_slope = fade_slope(v.distant_start, v.distant_end, -1e5f);
    put3(72, fade_end, near_slope);
    r[76] = -v.proximity_end * near_slope;
    r[77] = far_slope;
    r[78] = -v.distant_end * far_slope;

    Vec3 centre{};
    for (const Vec3& p : v.verts) centre = vec3_add(centre, vec3_scale(p, 0.125f));
    for (std::size_t f = 0; f < 6; ++f) {
        const Vec3& a = v.verts[kFaces[f][0]];
        const Vec3& b = v.verts[kFaces[f][1]];
        const Vec3& c = v.verts[kFaces[f][2]];
        const Vec3& d = v.verts[kFaces[f][3]];
        // The diagonals' cross product is the quad's normal even when one of its triangles is a sliver.
        Vec3 n = vec3_normalize(vec3_cross(vec3_sub(c, a), vec3_sub(d, b)));
        if (vec3_dot(n, vec3_sub(centre, a)) > 0.f) n = vec3_scale(n, -1.f);
        put3(80 + f * 4, n, vec3_dot(n, a));
    }
    for (std::size_t i = 0; i < 8; ++i) put3(104 + i * 4, v.verts[i], 1.f);
    put3(136, vec3_scale(v.colour, v.intensity), v.radius_offset);
    r[140] = -1.f;   // k_ls_smapidx: no shadow map
    return r;
}

Status VolumeLightPass::create(ID3D12Device* device, DXGI_FORMAT target, DXGI_FORMAT depth, bool reverse_z) {
    Status status;
    device_ = device;
    D3D12_DESCRIPTOR_RANGE depth_range{};
    depth_range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    depth_range.NumDescriptors = 1;
    depth_range.BaseShaderRegister = 1;
    D3D12_ROOT_PARAMETER params[3]{};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[0].Constants.Num32BitValues = kConstantWords;
    params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
    params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[2].DescriptorTable = {1, &depth_range};
    params[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    D3D12_ROOT_SIGNATURE_DESC root_desc{};
    root_desc.NumParameters = 3;
    root_desc.pParameters = params;
    dx::Com<ID3DBlob> blob;
    dx::Com<ID3DBlob> error;
    HRESULT hr = D3D12SerializeRootSignature(&root_desc, D3D_ROOT_SIGNATURE_VERSION_1, blob.put(), error.put());
    if (SUCCEEDED(hr)) hr = device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(root_.put()));
    if (FAILED(hr)) {
        status.add(dx::hr_blocking("RND.VOLUME_LIGHT.ROOT", "the volumetric light root signature", hr));
        return status;
    }

    D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
    desc.pRootSignature = root_.get();
    desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;   // the VS keeps only the faces its variant draws
    desc.RasterizerState.DepthClipEnable = TRUE;
    // Material blendmode 11: the PS writes in-scattered light and 1 - transmittance, composited "over".
    D3D12_RENDER_TARGET_BLEND_DESC& blend = desc.BlendState.RenderTarget[0];
    blend.BlendEnable = TRUE;
    blend.SrcBlend = D3D12_BLEND_ONE;
    blend.DestBlend = D3D12_BLEND_INV_SRC_ALPHA;
    blend.BlendOp = D3D12_BLEND_OP_ADD;
    blend.SrcBlendAlpha = D3D12_BLEND_ONE;
    blend.DestBlendAlpha = D3D12_BLEND_INV_SRC_ALPHA;
    blend.BlendOpAlpha = D3D12_BLEND_OP_ADD;
    blend.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    desc.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
    desc.DepthStencilState.DepthFunc = reverse_z ? D3D12_COMPARISON_FUNC_GREATER_EQUAL : D3D12_COMPARISON_FUNC_LESS_EQUAL;
    desc.SampleMask = UINT_MAX;
    desc.NumRenderTargets = 1;
    desc.RTVFormats[0] = target;
    desc.DSVFormat = depth;
    desc.SampleDesc.Count = 1;
    struct Variant {
        D3D12_SHADER_BYTECODE vs, ps;
        bool                  depth_test;   // back faces may sit behind the scene; their PSs clip to it
        const char*           name;
    };
    const Variant variants[3] = {
        {{kVolumeLightInsideVs, sizeof kVolumeLightInsideVs}, {kVolumeLightInsidePs, sizeof kVolumeLightInsidePs}, false, "volumelight-inside"},
        {{kVolumeLightNearVs, sizeof kVolumeLightNearVs}, {kVolumeLightNearPs, sizeof kVolumeLightNearPs}, false, "volumelight-near"},
        {{kVolumeLightOutsideVs, sizeof kVolumeLightOutsideVs}, {kVolumeLightOutsidePs, sizeof kVolumeLightOutsidePs}, true, "volumelight-outside"},
    };
    for (std::size_t i = 0; i < 3 && SUCCEEDED(hr); ++i) {
        desc.VS = variants[i].vs;
        desc.PS = variants[i].ps;
        desc.DepthStencilState.DepthEnable = variants[i].depth_test ? TRUE : FALSE;
        hr = dx::create_pipeline(device, variants[i].name, &desc, IID_PPV_ARGS(psos_[i].put()));
    }
    if (FAILED(hr)) status.add(dx::hr_blocking("RND.VOLUME_LIGHT.PSO", "the volumetric light pipeline states", hr));
    return status;
}

void VolumeLightPass::set_volumes(std::span<const codecs::VolumetricLight> volumes) {
    records_.resize(volumes.size() * kVolumeLightRecordFloats);
    for (std::size_t i = 0; i < volumes.size(); ++i) {
        const auto record = volumelight_record(volumes[i]);
        std::copy(record.begin(), record.end(), records_.begin() + static_cast<std::ptrdiff_t>(i * kVolumeLightRecordFloats));
    }
    ++version_;
}

Status VolumeLightPass::record(ID3D12GraphicsCommandList* cl, u32 slot_index, const View& view, D3D12_GPU_DESCRIPTOR_HANDLE scene_depth,
                               u32& draws) {
    Status status;
    draws = 0;
    if (empty() || !psos_[0] || !psos_[1] || !psos_[2] || slot_index >= kMaxSlots) return status;

    SlotBuffer&  slot = slots_[slot_index];
    const UINT64 bytes = records_.size() * sizeof(f32);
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
                status.add(dx::hr_blocking("RND.VOLUME_LIGHT.UPLOAD", "the volumetric light records", hr));
                return status;
            }
            slot.size = size;
        }
        std::memcpy(slot.cpu, records_.data(), bytes);
        slot.version = version_;
    }

    // The stock shaders apply k_view and k_proj to row vectors; the preview's matrices act on columns.
    VolumeLightConstants constants{};
    for (std::size_t i = 0; i < 4; ++i) {
        for (std::size_t j = 0; j < 4; ++j) {
            constants.view_rows[i][j] = view.view.m[j][i];
            constants.proj_rows[i][j] = view.proj.m[j][i];
        }
    }
    constants.eye[0] = view.eye.x;
    constants.eye[1] = view.eye.y;
    constants.eye[2] = view.eye.z;
    // CGVolumeHexahedronLight::Render divides by |inverse(proj) * (1, 1, 0, 1)|: the eye's distance to the
    // near-plane point at NDC (+1, +1) (the engine's projection is standard-Z, so NDC z 0 is the near plane).
    const f32 corner_x = (1.f - view.proj.m[0][2]) / view.proj.m[0][0];
    const f32 corner_y = (1.f - view.proj.m[1][2]) / view.proj.m[1][1];
    constants.near_radius = view.znear * std::sqrt(1.f + corner_x * corner_x + corner_y * corner_y);
    constants.depth_ab[0] = view.depth_ab[0];
    constants.depth_ab[1] = view.depth_ab[1];

    cl->SetGraphicsRootSignature(root_.get());
    cl->SetGraphicsRoot32BitConstants(0, kConstantWords, &constants, 0);
    cl->SetGraphicsRootShaderResourceView(1, slot.buffer->GetGPUVirtualAddress());
    cl->SetGraphicsRootDescriptorTable(2, scene_depth);
    cl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    for (const auto& pso : psos_) {
        cl->SetPipelineState(pso.get());
        cl->DrawInstanced(36, volume_count(), 0, 0);
        ++draws;
    }
    return status;
}

}  // namespace echo::render
