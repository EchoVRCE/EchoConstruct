#pragma once
// The Quest (Android) texture containers, written from a PC texture's metadata (QUEST_PLAN 4.3).
//
// A CGTextureResourceAndroid is the PC resource with three differences, each a named rule below:
//   - its resident-stream record is 16 bytes, not 24 (no linear size, no reserved word), so the
//     header is 248 bytes and an inline payload starts at byte 248;
//   - the payload is the raw blocks of each resident image with no DDS header, in the DDS order
//     (slice-major, then the largest resident level first);
//   - the format word at +216 names a Quest format (ASTC 8x8 for BC1-BC6H and BGRA8_SRGB, ASTC 4x4
//     for BC7), and every size word follows from that format's footprint.
// RawTexturePackfileAndroid holds one streamed level's raw blocks, like the PC packfile. The GPU
// stream is the payload when the PC one is, and 16 zero bytes when the payload is inline.
#include <echo/codecs/texture_resource.hpp>
#include <echo_contracts.hpp>

#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace echo::quest {

inline constexpr std::size_t kQuestTextureHeaderBytes = 248;
inline constexpr std::size_t kQuestTextureStubBytes = 16;

struct QuestFormatRule {
    std::uint32_t pc_dxgi = 0;
    std::uint32_t quest_format = 0;
    std::uint32_t block_w = 1, block_h = 1, bytes_per_block = 1;
    const char* name = "";
};

// The measured PC DXGI -> Quest format table (QUEST.TEXTURE.FORMAT).
std::span<const QuestFormatRule> quest_format_rules();

// Each rule can be switched off so a must-fail can show the oracle depends on it; a switched-off rule
// writes the PC value instead.
struct QuestTextureRules {
    std::vector<QuestFormatRule> formats;   // empty: quest_format_rules()
    bool format_word = true;       // +216: the Quest format
    bool quest_mip_sizes = true;   // +128..+191: per-level bytes in the Quest footprint
    bool raw_payload_size = true;  // +244: the resident blocks only, no DDS header
    bool short_record = true;      // the 16-byte resident record
    bool block_aligned_dims = true;  // +196/+200/+232/+236 rounded up to the footprint
};

struct QuestImageExtent {
    std::uint64_t offset = 0;
    std::uint64_t bytes = 0;
};

struct QuestStreamedLevel {
    std::uint32_t slot = 0;
    std::uint64_t asset = 0;   // the RawTexturePackfile id, unchanged from PC
    std::uint32_t bytes = 0;
};

struct QuestTexture {
    std::vector<std::uint8_t> header;          // kQuestTextureHeaderBytes when every rule is on
    std::vector<QuestImageExtent> resident;    // payload order, computed from the PC images
    std::vector<QuestStreamedLevel> streamed;
    std::uint64_t payload_bytes = 0;
    bool payload_in_gpu_stream = false;
};

// The Quest header and payload layout from a decoded PC texture. Refuses
// QUEST.TEXTURE.FORMAT_UNMAPPED, QUEST.TEXTURE.SIZE (a PC level size that is not a whole number of
// its images) and QUEST.TEXTURE.TOO_BIG.
Result<QuestTexture> transform_texture(const codecs::TextureResource& pc, const QuestTextureRules& rules = {});

// Cuts a Quest payload into the resident images at the computed extents. Refuses
// QUEST.TEXTURE.EXTENTS unless the extents consume the payload exactly.
Result<std::vector<std::span<const std::uint8_t>>> slice_quest_payload(const QuestTexture&,
                                                                      std::span<const std::uint8_t> payload);

struct QuestTextureFiles {
    std::vector<std::uint8_t> resource;
    std::vector<std::uint8_t> gpu;
};

// Both Quest files from the header and one block run per resident image. Refuses
// QUEST.TEXTURE.EXTENTS when an image's size differs from its extent.
Result<QuestTextureFiles> write_quest_texture(const QuestTexture&,
                                              std::span<const std::span<const std::uint8_t>> images);

// A streamed level's packfile. Refuses QUEST.TEXTURE.PACKFILE when the blocks are not the level's size.
Result<std::vector<std::uint8_t>> write_quest_packfile(const QuestStreamedLevel&, std::span<const std::uint8_t> blocks);

}  // namespace echo::quest
