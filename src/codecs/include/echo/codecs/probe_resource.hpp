#pragma once

// CGReflectionProbeResourceWin10 -- a level's reflection-probe metadata (SReflectionProbeMetaData).
// The cube faces themselves live in the GPU sidecar (bucket 0x5004F0B9F6645271, named like the
// level): probe i occupies gpuoffsets[i] .. +524,448 B of it, gpumemsize bytes in all.
//
// On disk: a 344-B header of six 56-B CTable descriptors (boxes, spheres,
// points, mipcounts, boundingboxes, gpuoffsets), then u32 gpumemsize @336 and u32 textureformat
// @340, then each table's rows back to back. A table's rows start at the next multiple of
// max(4, descriptor alignment) and number descriptor+48. The descriptor's pointer,
// byte size and +40 size are runtime state the engine rewrites on attach; they are derived here.
//
// All-or-nothing: the cube array is created only if EVERY probe's
// mipcount is nonzero, so the encoder refuses a zero mipcount.

#include <array>
#include <cstddef>
#include <optional>
#include <span>
#include <vector>

#include <echo_contracts.hpp>

namespace echo::codecs {

inline constexpr u32 kProbeTextureFormatBc6hUf = 59;      // engine ETextureFormat, not DXGI
inline constexpr u32 kProbeCubeBytes = 524'448;            // 6 faces x 256^2 BC6H, 9 mips
// The shaders pick the cube-array slice as LPIDX & 255 (DXIL, research B_reflection.md): a 257th
// probe would sample probe 0's cube.
inline constexpr std::size_t kMaxReflectionProbes = 256;

// The descriptor fields the engine keeps across attach. Stock: grow_chunk 32, alignment 0, flags 1.
struct ProbeTableMeta {
    u64 grow_chunk{32};   // +32
    u32 alignment{};      // +24
    u32 flags{1};         // +28
};

struct ProbeBox {         // SGProbeBox, influence box: a probe wins inside it
    Quat invrot;          // +0
    Vec3 center;          // +16
    Vec3 min;             // +28
    Vec3 max;             // +40
    u32  probeidx{};      // +52
};
static_assert(sizeof(ProbeBox) == 56);

struct ProbeSphere {      // SGProbeSphere
    Vec3 center;
    f32  radius{};
    u32  probeidx{};
};
static_assert(sizeof(ProbeSphere) == 20);

struct ProbePoint {       // SGProbePoint, the nearest-point selection site
    Vec3 position;
    u32  probeidx{};
};
static_assert(sizeof(ProbePoint) == 16);

struct ProbeBoundingBox {         // SGProbeBoundingBox, the per-probe parallax box
    f32  rot[9]{};                // +0   3x3, local <- world
    Vec3 probepos;                // +36  capture position
    Vec3 min;                     // +48  local
    Vec3 max;                     // +60  local
    f32  normalizations[20]{};    // +72  zero on every stock probe
};
static_assert(sizeof(ProbeBoundingBox) == 152);

struct ReflectionProbeResource {
    std::vector<ProbeBox>         boxes;
    std::vector<ProbeSphere>      spheres;
    std::vector<ProbePoint>       points;
    std::vector<u32>              mipcounts;        // per probe; 9 on every stock probe
    std::vector<ProbeBoundingBox> boundingboxes;    // per probe
    std::vector<u32>              gpuoffsets;       // per probe, byte offset into the sidecar
    std::array<ProbeTableMeta, 6> tables{};         // header order: the six tables above
    u32                           gpumemsize{};     // sidecar bytes; 0 = no sidecar is read
    u32                           textureformat{kProbeTextureFormatBc6hUf};
};

Result<ReflectionProbeResource> decode_probe_resource(std::span<const u8>);
// Refuses what the engine would misread: a probe with mipcount 0, per-probe tables whose row counts
// differ, more than kMaxReflectionProbes probes, a box, sphere or point naming a probe that does
// not exist, and a probe whose sidecar extent is empty or runs past gpumemsize. The engine takes
// probe i's extent as gpuoffsets[i+1] (gpumemsize for the last) minus gpuoffsets[i];
// for BC6H it must be exactly one kProbeCubeBytes cube, the shape of the
// 256^2 x 9-mip array the engine creates.
Result<std::vector<u8>>         encode_probe_resource(const ReflectionProbeResource&);

// The GPU sidecar (bucket 0x5004F0B9F6645271, named like the level): one kProbeCubeBytes cube per
// probe in probe order, no header. A cube is its 6 faces in D3D order, each face its BC6H mip chain
// 256^2 .. 1^2 back to back (kProbeFaceBytes).
inline constexpr u32 kProbeFaceBytes = kProbeCubeBytes / 6;   // 87,408
struct ProbeCubeBlocks {
    std::array<std::vector<u8>, 6> faces;
};
// Refuses a length that is not a whole number of cubes, or more than kMaxReflectionProbes cubes.
Result<std::vector<ProbeCubeBlocks>> decode_probe_sidecar(std::span<const u8>);

// The environment radiance a level's reflection cubes show as a neutral constant background (ENVRAD,
// our notes), or nullopt. Over every face's 256^2 mip: a texel is neutral when its
// luminance exceeds 1e-4 and (max - min) / max < 1 %. The level qualifies when neutral texels are over 2 % of
// all and some 1/32-EV luminance bin of them holds at least 1 % of all texels; the value is the mean colour
// of the neutral texels in the lowest such bin and its two neighbours.
std::optional<std::array<f32, 3>> probe_environment(std::span<const u8> sidecar);
// Refuses a face that is not exactly one mip chain, or more than kMaxReflectionProbes cubes.
Result<std::vector<u8>>              encode_probe_sidecar(std::span<const ProbeCubeBlocks>);

}  // namespace echo::codecs
