#pragma once
// VOLLIGHT3: the game's light shafts (CGShaderSetResourceWin10\volumelight.bin elements 2, 6 and 10) over the
// HDR scene after every translucent draw: one instanced draw per variant, additive over premultiplied alpha.
// The per-volume constants are built when the rows change; a frame uploads only the view constants.
#include <array>
#include <span>
#include <vector>

#include <echo/codecs/volumetric_lights.hpp>
#include <echo/renderer/camera.hpp>

#include "d3d12_util.hpp"

namespace echo::render {

inline constexpr u32 kVolumeLightRecordFloats = 144;   // the 564-byte lightshaftcb, padded to 36 registers

// The engine's lightshaftcb for a static row (CGVolumeHexahedronLight; VOLLIGHT2 §lightshaftcb).
std::array<f32, kVolumeLightRecordFloats> volumelight_record(const codecs::VolumetricLight&);

class VolumeLightPass {
public:
    static constexpr u32 kMaxSlots = 4;

    Status create(ID3D12Device*, DXGI_FORMAT target, DXGI_FORMAT depth, bool reverse_z);
    void   set_volumes(std::span<const codecs::VolumetricLight>);
    bool   empty() const noexcept { return records_.empty(); }
    u32    volume_count() const noexcept { return static_cast<u32>(records_.size() / kVolumeLightRecordFloats); }

    struct View {
        Mat4 view;
        Mat4 proj;
        Vec3 eye;
        f32  znear{};
        std::array<f32, 2> depth_ab{};
    };
    // The HDR target and the scene depth (read-only) are bound, with the shader-visible heap holding `scene_depth`.
    Status record(ID3D12GraphicsCommandList*, u32 slot, const View&, D3D12_GPU_DESCRIPTOR_HANDLE scene_depth, u32& draws);

private:
    struct SlotBuffer {
        dx::Com<ID3D12Resource> buffer;
        u8*                     cpu{};
        UINT64                  size{};
        u64                     version{};
    };

    ID3D12Device*                     device_{};
    dx::Com<ID3D12RootSignature>      root_;
    std::array<dx::Com<ID3D12PipelineState>, 3> psos_;   // inside, near, outside: the engine's draw order
    std::vector<f32>                  records_;
    std::array<SlotBuffer, kMaxSlots> slots_;
    u64                               version_{1};
};

}  // namespace echo::render
