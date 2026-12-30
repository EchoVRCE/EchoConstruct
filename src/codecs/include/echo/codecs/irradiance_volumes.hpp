#pragma once

// CGIrradianceVolumesData -- the scene member at CGSceneData+280 that lights every dynamic thing
// (players, disc, props, particles). Stored inside CGSceneResourceWin10; `SceneResource::
// irradiance_volumes` holds these bytes and `splice_irradiance_volumes` replaces them.
//
// On disk [CGIrradianceVolumesData::AttachToStream]: five
// CTables (u32 count + rows): the 120-B volume rows and four CSymbol64 name tables; then four
// CMemBlocks (u32 byte count + bytes, no padding); then a u64 attach flag: AttachToStream streams it
// into this+408 and at once stores 1 over it, so no file value is ever seen. The decoder skips it
// and the encoder writes 0, as all 626 stock scenes do.
//
// Stock laws (all 626 scenes): a volume's offsets are running byte sums in volume order; the
// texture table holds 4 names per volume at textureoffset, the other three one per volume; the
// light-shadow block holds samplecount values for a shadowbake volume and a single stub otherwise.

#include <span>
#include <vector>

#include <echo_contracts.hpp>

namespace echo::codecs {

struct IrradianceVolume {             // SGIrradianceVolumeData
    u64  sampleoffset{};              // +0   bytes into samples
    u64  diffusesampleoffset{};       // +8   bytes into diffusesamples
    u64  dirshadowsampleoffset{};     // +16  bytes into dirshadowsamples
    u64  lightshadowsampleoffset{};   // +24  bytes into lightshadowsamples
    u64  samplecount{};               // +32  nx*ny*nz, n = floor(2(|h|-0.01)/step)+1, x fastest
    u64  textureoffset{};             // +40  index into texturenames (4 per volume)
    u32  shadowbake{};                // +48  1 = the light-shadow samples are baked
    u32  primarylighttype{};          // +52
    u32  dirlightidx{};               // +56  type 1: level-light bit mask; type 2: light index
    f32  xstep{};                     // +60  probe spacing, m
    f32  ystep{};                     // +64
    f32  zstep{};                     // +68
    u32  basistype{};                 // +72  the engine accepts only 0
    Vec3 center;                      // +76  OBB
    Quat rotation;                    // +88  x, y, z, w
    Vec3 half_extents;                // +104
    u32  ignoredynamic{};             // +116
};
static_assert(sizeof(IrradianceVolume) == 120);

struct IrradianceSample {             // fp16 bits; c0 = DC, c1..c3 directional terms biased at 0.5
    u16 r[4]{};
    u16 g[4]{};
    u16 b[4]{};
};
static_assert(sizeof(IrradianceSample) == 24);

struct DiffuseSample {                // fp16 RGB, 0.2821 * c0
    u16 rgb[3]{};
};
static_assert(sizeof(DiffuseSample) == 6);

struct IrradianceVolumesData {
    std::vector<IrradianceVolume> volumes;
    std::vector<u64>              texturenames;            // k_irradiance_0..3, R11G11B10F 3-D
    std::vector<u64>              dirshadowvolumenames;    // BC4 3-D
    std::vector<u64>              lightshadowvolumenames;  // BC4 3-D
    std::vector<u64>              diffusetexturenames;     // k_irradiance_diffuse, R11G11B10F 3-D
    std::vector<IrradianceSample> samples;
    std::vector<u16>              dirshadowsamples;        // fp16 baked directional visibility
    std::vector<u16>              lightshadowsamples;      // fp16 baked primary-light visibility
    std::vector<DiffuseSample>    diffusesamples;
};

Result<IrradianceVolumesData> decode_irradiance_volumes(std::span<const u8>);
// Refuses a basistype other than 0, a volume whose samples or texture names fall outside their
// tables, and a dirshadow, lightshadow or diffuse name table without exactly one name per volume:
// the engine would read past them.
Result<std::vector<u8>>       encode_irradiance_volumes(const IrradianceVolumesData&);

}  // namespace echo::codecs
