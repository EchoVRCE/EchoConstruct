#pragma once

// CGLightMapResourceWin10 -- `CGLightMapData`, the level's lightmap page table.
//
// CGLightMapData::AttachToStream, as the file lays it out:
//   +0   u32 meshinstancebindings count     0 on 635/635
//   +4   u32 meshinstancebindings status    0 on 635/635; written 0, see below
//   +8   u32 page count P
//   +12  P x 40-byte SLightMapTextureNames  five u64 texture ids per page
//   then u64 gpudatasize, u32 elementsize, u32 lightuvcount
// so a file is exactly 28 + 40 * P bytes, which holds on 635/635 including the zero-page files.
//
// +4 lands at CGLightMapData+56. The libr15 Serialize saves it under the key "status" right after
// the meshinstancebindings CMap: it is that map's own status word, bit0 = "sort before lookup"
// [GenericFind]. In the PC game nothing reads it: AttachToStream streams it in, the constructor zeroes
// it, and Reset and every consumer of the data (CGLightMaps Initialize, RefreshTextures, Shutdown,
// CGLightMapResource) read only the page count at +112 and the pages at +64.
// The map is also always empty here (the reader refuses bindings). So the reader skips the word and
// the writer emits the stock 0.
//
// The renderer's `decode_light_map_resource` reads the same layout for preview binding; this is the
// codec half, which also writes it, and carries every word so the round trip is byte-exact.

#include <array>
#include <cstdint>
#include <span>
#include <vector>

#include <echo_contracts.hpp>

namespace echo::codecs {

// Slot order inside a page, fixed by SLightMapTextureNames: GI (k_ambient_lightmaps), AO0, AO1,
// directional-light occlusion, punctual-light occlusion.
inline constexpr std::uint32_t kLightMapPageSlots = 5;
// A slot holding this id takes the engine default for that slot alone.
inline constexpr std::uint64_t kLightMapNoTexture = 0xFFFFFFFFFFFFFFFFull;

struct LightMapResource {
    static constexpr std::size_t kHeaderBytes = 12;
    static constexpr std::size_t kPageBytes = 40;
    static constexpr std::size_t kTailBytes = 16;

    std::vector<std::array<std::uint64_t, kLightMapPageSlots>> pages;
    std::uint64_t gpu_data_size = 0;
    std::uint32_t element_size = 0;
    std::uint32_t light_uv_count = 0;
};

// REFUSES a non-zero meshinstancebindings count: its 32-byte element has no test vector in the
// corpus, and skipping it on a guess would shift every page. Also refuses any length other than
// 28 + 40 * P.
Result<LightMapResource> read_light_map_resource(std::span<const std::uint8_t> bytes);

// Exactly 28 + 40 * pages.size() bytes. Pure.
std::vector<std::uint8_t> encode_light_map_resource(const LightMapResource&);

}  // namespace echo::codecs
