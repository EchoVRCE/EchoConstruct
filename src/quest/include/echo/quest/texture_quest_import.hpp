#pragma once
// Quest textures back to PC (QUEST_IMPORT_DESIGN 6.1). The rule: a Quest map opens like any PC map,
// its textures as close to the original as possible and as full size as is supported. So a texture the PC game
// also ships (same name) comes in as the PC original, never re-encoded from the lossy Quest copy, and only
// Quest-only textures are converted: decoded once at their stored size, every level and slice, encoded to the PC
// format their role needs, and judged against the decoded Quest pixels.
//
// Formats: ASTC colour -> BC7 Fast, then Normal (sRGB kept), else raw B8G8R8A8; normals -> BC5, else raw; one channel -> BC4, else
// raw R8; words 47 / 32 -> the raw PC float format when the level's PC twins of the same shape store it raw,
// else BC6H_UF16; raw words 0 / 14 / 15 -> the same raw PC format, byte-exact. BC1 and BC3 are never chosen.
// Every level is written resident (a converted texture has no PC packfile to stream from).
#include <echo/quest/texture_quest_encode.hpp>
#include <echo_contracts.hpp>

#include <array>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace echo::quest {

class QuestSource;

inline constexpr u64 kPcTextureType = 0x4A4C32C49300B8A0ull;       // cgtextureresourceWin10
inline constexpr u64 kPcTextureGpuType = 0xBEAC1969CB7B8861ull;    // its gpu stream
inline constexpr u64 kPcTexturePackType = 0xAE49FAD43254367Aull;   // RawTexturePackfileWin10

// The Android resource header: the PC layout up to +232, then the 16-byte resident record.
struct QuestTextureHeader {
    std::array<std::int64_t, 16> streamed_asset{};   // indexed from the smallest level; -1 = resident
    std::array<u32, 16> mip_size{};
    u32 gpu_stream = 0, width = 0, height = 0, total_mips = 0, array_size = 0;
    u32 quest_format = 0, srgb = 0, is_array = 0, is_volume = 0;
    u32 res_width = 0, res_height = 0, res_mips = 0, payload_size = 0;
    u32 slices() const noexcept { return array_size == 0 ? 1 : array_size; }
};
// Refuses QUEST.TEXTURE.HEADER: shorter than 248 bytes, a zero or over-16384 size, no levels or more than 16, more
// resident levels than levels, more than 2048 slices, or a payload that runs past the file.
Result<QuestTextureHeader> parse_quest_texture_header(std::span<const u8> resource);

// The ASTC footprint a Quest word names; nothing for a raw or unknown word.
std::optional<Footprint> quest_word_footprint(u32 word) noexcept;
bool quest_word_srgb(u32 word) noexcept;

using QuestPackfileReader = std::function<std::optional<std::vector<u8>>(u64 asset)>;
// The stored bytes of every image, slice-major, each slice's levels largest first; streamed levels come through
// `packfile`. Refuses QUEST.TEXTURE.IMAGES when a size disagrees with the word's footprint, a streamed level's
// packfile is missing, or the resident images do not consume the payload exactly.
Result<std::vector<std::vector<u8>>> quest_texture_images(const QuestTextureHeader&, std::span<const u8> resource,
                                                         std::span<const u8> gpu, const QuestPackfileReader&);
// Every image decoded, same order: rgba8 in the stored space (sRGB bytes stay sRGB) for ASTC and the LDR raw words,
// rgba16f for words 47 and 32. Refuses QUEST.TEXTURE.FORMAT for a word it does not know.
Result<std::vector<QuestSourceLevel>> decode_quest_texture(const QuestTextureHeader&, std::span<const std::vector<u8>> images);

// The role, when the caller knows it from the material slots or the F8 references; Auto reads channel statistics.
enum class QuestTextureUse : u8 { Auto, Color, Normal, Data, Lightmap };
struct QuestTextureHints {
    QuestTextureUse use = QuestTextureUse::Auto;
    std::optional<u32> float_copy_dxgi;   // 26 or 10: the PC twins of this word and shape are stored raw
};

enum class QuestTexturePath : u8 { Twin, Converted, Unsupported };
std::string_view quest_texture_path_name(QuestTexturePath) noexcept;

struct QuestTextureConversion {
    u64 name = 0;
    QuestTexturePath path = QuestTexturePath::Unsupported;
    std::string reason;                    // Unsupported: why. Converted: the format choice and any gate miss
    u32 quest_format = 0, pc_dxgi = 0, width = 0, height = 0, levels = 0, slices = 0;
    std::string tried;                     // each format tried and its error, in order
    double psnr_db = 0, tile_p5_db = 0;    // level 0 of every slice vs the decoded Quest pixels (HDR: log2(1+x))
    double mean_angle_deg = 0, max_tile_angle_deg = 0;   // normals
    bool exact = false, below_gate = false, cache_hit = false;
    double decode_ms = 0, encode_ms = 0;
    std::vector<u8> resource, gpu;         // the PC files; a Twin's are the PC original bytes
};

// The converter's and the BC encoders' version: a persisted conversion is reused only under the same one.
std::string quest_texture_cache_version();
inline constexpr std::uint64_t kQuestTextureCacheBytes = 4ull << 30;

// Conversions keyed by (Quest content, hints). Without a directory they live in memory. With one, each is a file
// named by its key and `version`, written under a unique temp name and renamed into place; a file whose header, key,
// version, size or checksum disagrees is a miss and is removed. Past `max_bytes` the least recently used files go.
class QuestTextureCache {
public:
    explicit QuestTextureCache(std::filesystem::path dir = {}, std::uint64_t max_bytes = kQuestTextureCacheBytes,
                               std::string version = quest_texture_cache_version());
    std::optional<QuestTextureConversion> find(u64 key);
    void store(u64 key, const QuestTextureConversion&);
    std::size_t hits() const;
    std::size_t misses() const;
    std::uint64_t disk_bytes() const;
    // Test seam: disk entries are served without their checksum, as a cache that trusts its files would.
    static void skip_validation_for_tests(bool on) noexcept;

private:
    struct DiskEntry {
        std::uint64_t bytes = 0, used = 0;
    };
    u64 file_key(u64 key) const;
    std::filesystem::path entry_path(u64 file_key) const;
    void index_locked(u64 file_key, std::uint64_t bytes);
    void drop_locked(u64 file_key);
    void evict_locked(std::optional<u64> keep);

    std::filesystem::path dir_;
    std::uint64_t max_bytes_ = 0, version_hash_ = 0, disk_bytes_ = 0, tick_ = 0;
    mutable std::mutex mutex_;
    std::unordered_map<u64, QuestTextureConversion> entries_;   // without a directory only
    std::unordered_map<u64, DiskEntry> disk_;                   // by file key, every version in the folder
    std::size_t hits_ = 0, misses_ = 0;
};

// One Quest-only texture (`gpu` empty when it has no gpu stream). Never refuses: a texture it cannot convert comes
// back Unsupported with the reason.
QuestTextureConversion convert_quest_texture(u64 name, std::span<const u8> resource, std::span<const u8> gpu,
                                             const QuestPackfileReader&, const QuestTextureHints& = {},
                                             QuestTextureCache* = nullptr);

// The PC files of an exact uncompressed stand-in for a texture whose conversion encodes: ASTC words as B8G8R8A8
// (sRGB kept), word 32 as its float copy, word 47 as R11G11B10_FLOAT, every level and slice at the Quest size.
// nullopt when convert_quest_texture only copies the texture (raw LDR words, volumes) or cannot read it.
std::optional<QuestTextureConversion> preview_quest_texture(u64 name, std::span<const u8> resource, std::span<const u8> gpu,
                                                            const QuestPackfileReader&);

// The PC files decode and keep every level and slice at the Quest size, all resident, in `pc_dxgi`. Refuses
// QUEST.TEXTURE.PC_DECODE and QUEST.TEXTURE.DOWNSCALED, so a converter that drops or shrinks a level is caught.
Status check_full_size(const QuestTextureHeader&, u32 pc_dxgi, std::span<const u8> pc_resource, std::span<const u8> pc_gpu);

// PC originals by name: <manifest>/cgtextureresourceWin10/<name>.bin and the gpu stream beside it. `corpus` is a
// manifest folder or the folder holding them; the first folder that has a name wins.
class PcTextureTwins {
public:
    static PcTextureTwins scan(const std::filesystem::path& corpus);
    bool has(u64 name) const noexcept { return files_.count(name) != 0; }
    std::optional<std::pair<std::vector<u8>, std::vector<u8>>> read(u64 name) const;   // resource, gpu
    std::size_t size() const noexcept { return files_.size(); }

private:
    std::unordered_map<u64, std::pair<std::filesystem::path, std::filesystem::path>> files_;
};

// A level's textures by name, in input order. Twins carry the PC original bytes; the rest convert on `workers`
// threads (0: hardware). Words 47 / 32 take the raw PC float format when every PC twin of that word and shape
// (array or not) among `names` stores it raw. `hints` may be empty.
std::vector<QuestTextureConversion> import_quest_textures(const QuestSource&, const PcTextureTwins&, std::span<const u64> names,
                                                          const std::function<QuestTextureHints(u64)>& hints = {},
                                                          QuestTextureCache* = nullptr, unsigned workers = 0);

std::string quest_texture_import_header();
std::string quest_texture_import_row(const QuestTextureConversion&);

}  // namespace echo::quest
