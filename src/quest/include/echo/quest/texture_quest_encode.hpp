#pragma once
// Quest texture encoding. The rule: a PC level exported to Quest stays as close to
// the PC look as the headset allows. So every texture keeps the PC pixels at full PC resolution with
// every level the PC has, in the most compact ASTC footprint that passes a detail gate measured against
// the PC pixels (6x6, 5x5 or 4x4). A probe encodes a small sample of the texture at each footprint and picks
// the sparsest that passes; the whole level is then encoded once and gated, and only a gate failure retries
// it once, at the densest footprint under a deeper search. A texture neither encode carries stays uncompressed. Stock Quest's 8x8
// footprint is never chosen by default. A per-texture override can force a footprint, keep a texture raw, or
// cap its size; it is optional.
//
// The engine maps the format word through libr15's ETextureFormat -> VkFormat table (0x2C65A5C) and has
// no SFLOAT ASTC, so every ASTC word is a UNORM or sRGB image. An Hdr source wholly inside [0,1] is
// encoded as LDR ASTC; any other Hdr source stays raw as R11G11B10F (word 47) or RGBA16F (word 32).
#include <echo_contracts.hpp>

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace echo::quest {

// Color: albedo and other sRGB images. Normal: two-channel tangent normals (BC5 on PC). Data: linear
// masks and data channels, judged per channel. Hdr: half-float sources (BC6H on PC).
enum class TextureRole : std::uint8_t { Color, Normal, Data, Hdr };
std::string_view texture_role_name(TextureRole) noexcept;
// The role a PC DXGI format implies: BC5 Normal, BC6H and the float formats Hdr, any other sRGB format
// Color, the rest Data.
TextureRole texture_role_of(std::uint32_t pc_dxgi) noexcept;

// One row per role; QUEST_Q4B.md gives the measurements behind the numbers. Every error is measured on
// level 0 against the decoded PC pixels, over the channels the PC format carries, in 8x8-texel tiles for
// the worst-tile bounds so one bad region fails a texture that is fine on average.
struct DetailGate {
    TextureRole role;
    double min_psnr_db;          // Color/Hdr: over all carried channels. Data: every channel on its own
    double min_tile_psnr_db;     // the worst tile, same channel rule
    double max_mean_angle_deg;   // Normal: mean angle between the decoded and the PC normal
    double max_tile_angle_deg;   // Normal: the worst tile's mean angle
};
std::span<const DetailGate> quest_detail_gates() noexcept;
const DetailGate& detail_gate(TextureRole) noexcept;

// An ASTC footprint; 0x0 is uncompressed.
struct Footprint {
    std::uint8_t w = 0, h = 0;
    bool raw() const noexcept { return w == 0; }
    friend bool operator==(Footprint, Footprint) = default;
};
inline constexpr Footprint kRawFootprint{0, 0};
// Compact to safe: the probe tries them in this order, and a gate failure retries the last one.
inline constexpr Footprint kTrialFootprints[] = {{6, 6}, {5, 5}, {4, 4}};
std::string footprint_name(Footprint);
std::optional<Footprint> parse_footprint(std::string_view);   // "6x6", "raw"; nothing otherwise

// The Quest format word of an ASTC footprint: the ASTC 2D footprints in order from 4x4 (73) to 8x8
// (87), UNORM then sRGB. Every one is verified in the engine's table (0x2C65A5C) and its block-size
// tables; stock data witnesses 73/74 (4x4) and 87/88 (8x8).
std::uint32_t quest_astc_format(Footprint, bool srgb) noexcept;
// Raw ETextureFormat words (libr15 table 0x2C65A5C -> VkFormat; bytes per texel from table 0x2C658B8).
inline constexpr std::uint32_t kQuestRawR8 = 0;            // VK R8_UNORM (9), 1 B; stock
inline constexpr std::uint32_t kQuestRawRgba8 = 14;        // VK B8G8R8A8_UNORM (44), 4 B, BGRA bytes; stock
inline constexpr std::uint32_t kQuestRawRgba8Srgb = 15;    // VK B8G8R8A8_SRGB (50), 4 B; the engine's sRGB partner of 14
inline constexpr std::uint32_t kQuestRawRgba16F = 32;      // VK R16G16B16A16_SFLOAT (97), 8 B; no stock file uses it
inline constexpr std::uint32_t kQuestRawR11G11B10F = 47;   // VK B10G11R11_UFLOAT_PACK32 (122), 4 B; stock (64 files)

// DXGI R11G11B10_FLOAT bits (R in bits 0..10, G 11..21, B 22..31), the same layout as word 47. Packing
// rounds to nearest even, clamps negatives to 0 and finite overflow to the largest finite value; a half
// unpacked from these bits packs back to the same bits.
std::uint32_t pack_r11g11b10f(std::uint16_t r, std::uint16_t g, std::uint16_t b) noexcept;
void unpack_r11g11b10f(std::uint32_t bits, std::uint16_t rgb[3]) noexcept;

// The decoded PC pixels of one level. LDR sources fill rgba8 (sRGB sources in sRGB bytes, as stored);
// Hdr sources fill rgba16f (half floats).
struct QuestSourceLevel {
    std::uint32_t width = 0, height = 0;
    std::vector<std::uint8_t> rgba8;
    std::vector<std::uint16_t> rgba16f;
};
// One ASTC image decoded as the headset samples it (QI1): LDR, or LDR sRGB with the bytes left in sRGB, since
// no Quest word is an SFLOAT ASTC. `half_float` writes rgba16f instead of rgba8. The encoder's own check decodes
// through here. Refuses QUEST.TEXTURE.DECODE for a footprint no word names and for blocks that are not exactly
// width x height at `fp`, so a header naming the wrong footprint never decodes another footprint's blocks.
Result<QuestSourceLevel> decode_quest_astc(std::span<const std::uint8_t> blocks, Footprint fp, bool srgb, std::uint32_t width,
                                           std::uint32_t height, bool half_float = false);

struct QuestSourceTexture {
    std::string name;
    std::uint32_t pc_dxgi = 0;
    bool srgb = false;
    TextureRole role = TextureRole::Color;
    std::vector<QuestSourceLevel> levels;   // largest first: every level the PC has
    // The other 2-D layers (array slices, then volume depth layers), each a chain like `levels` with the same sizes;
    // a volume layer stops at the level where the depth runs out. One footprint carries every layer, so a footprint
    // passes only when every layer's first written level passes.
    std::vector<std::vector<QuestSourceLevel>> layers;
};

// The per-texture override (a project's quest_textures.tsv; no editor UI yet).
struct QuestTextureOverride {
    std::optional<Footprint> footprint;   // forced; kRawFootprint keeps it uncompressed
    std::uint32_t max_size = 0;           // 0: none; else levels wider or taller are dropped
};
using QuestTextureOverrides = std::unordered_map<std::string, QuestTextureOverride>;   // by texture name
// Rows "<texture>\t<footprint|auto>\t<max size|0>"; '#' lines and blank lines are skipped. Refuses
// QUEST.TEXTURE.OVERRIDE on a malformed row, naming its line.
Result<QuestTextureOverrides> parse_quest_texture_overrides(std::string_view text);

class QuestEncodeCache;

enum class AstcPreset : std::uint8_t { Fast, Medium, Thorough };

// The refusal an encode stopped by `QuestEncodeOptions::cancel` returns; the export's kEmitCancelled.
inline constexpr std::string_view kQuestEncodeCancelled = "QUEST.EXPORT.CANCELLED";

struct QuestEncodeOptions {
    AstcPreset preset = AstcPreset::Fast;
    unsigned threads = 1;                  // astcenc threads for this texture, borrowed from the worker cap
    QuestEncodeCache* cache = nullptr;     // level blocks keyed by pixels
    const QuestTextureOverrides* overrides = nullptr;
    std::span<const Footprint> trials = kTrialFootprints;
    const std::atomic<bool>* cancel = nullptr;   // checked after each footprint trial
};

// Level 0 at one footprint against the PC pixels.
struct GateMeasure {
    Footprint footprint;
    double psnr_db = 0;            // Data: the weakest channel
    double worst_tile_db = 0;      // Data: the weakest channel's worst tile
    double mean_angle_deg = 0;     // Normal only
    double worst_tile_angle_deg = 0;
    bool pass = false;
};

struct QuestEncodedTexture {
    Footprint footprint;                    // kRawFootprint when kept raw
    std::uint32_t quest_format = 0;
    std::uint32_t bytes_per_block = 16;     // raw: bytes per texel (1, 4 or 8)
    std::uint32_t width = 0, height = 0;    // the first written level
    std::uint32_t levels_dropped = 0;       // only by a max-size override
    bool kept_raw = false, overridden = false;
    GateMeasure measure;                    // at the chosen footprint (raw: exact)
    std::vector<GateMeasure> trials;        // whole-level encodes, in trial order (at most two)
    std::vector<GateMeasure> probes;        // the footprint probe's sample, sparsest first; the cache does not keep them
    std::vector<std::vector<std::uint8_t>> levels;   // blocks (raw: texels) per written level
    std::vector<std::vector<std::vector<std::uint8_t>>> layer_levels;   // per QuestSourceTexture::layers entry, the same
    unsigned encodes = 0, cache_hits = 0;   // whole-level encodes; the probe's sample encodes are not counted
    std::string note;                       // why a texture is raw, forced or not at full size
};

// A whole texture's cache key: sha256 over the PC source bytes and the encode setup, first 128 bits.
struct QuestEncodeKey {
    std::uint64_t hi = 0, lo = 0;
    friend bool operator==(const QuestEncodeKey&, const QuestEncodeKey&) = default;
};
// `source` is the PC CPU row, the GPU row and each streamed level's packfile, in that order. The key covers the
// encoder version, the preset, the override row (footprint and max size) and the trial list.
QuestEncodeKey quest_encode_key(std::span<const std::span<const std::uint8_t>> source, const QuestEncodeOptions&,
                                const QuestTextureOverride* override_row);

// Two kinds of entry share one folder: level blocks keyed by decoded pixels (the encoder's reuse) and whole encoded
// textures keyed by source bytes (the export's reuse, which needs no decode). Without a directory they live in
// memory. With one, each entry is a file named by its key and the encoder version, written under a unique temp name
// and renamed; a file whose header, key, version, size or checksum disagrees is a miss and is removed; past
// `max_bytes` the least recently used files go. Disk entries are never held in memory.
class QuestEncodeCache {
public:
    explicit QuestEncodeCache(std::filesystem::path dir = {}, std::uint64_t max_bytes = 8ull << 30);
    std::optional<std::vector<std::uint8_t>> find(std::uint64_t key);
    void store(std::uint64_t key, const std::vector<std::uint8_t>& blocks);
    std::optional<QuestEncodedTexture> find_texture(const QuestEncodeKey&);
    void store_texture(const QuestEncodeKey&, const QuestEncodedTexture&);
    std::size_t hits() const;
    std::size_t misses() const;
    std::uint64_t disk_bytes() const;
    // Test seam: disk entries are served without their checksum, as a cache that trusts its files would.
    static void skip_validation_for_tests(bool on) noexcept;

private:
    struct DiskEntry {
        std::uint64_t bytes = 0, used = 0;
    };
    std::optional<std::vector<std::uint8_t>> find_payload(std::uint64_t file_key);
    void store_payload(std::uint64_t file_key, const std::vector<std::uint8_t>& payload);
    std::filesystem::path entry_path(std::uint64_t file_key) const;
    void index_locked(std::uint64_t file_key, std::uint64_t bytes);
    void drop_locked(std::uint64_t file_key);
    void evict_locked(std::optional<std::uint64_t> keep);

    std::filesystem::path dir_;
    std::uint64_t max_bytes_ = 0, disk_bytes_ = 0, tick_ = 0;
    mutable std::mutex mutex_;
    std::unordered_map<std::uint64_t, std::vector<std::uint8_t>> memory_;   // without a directory only
    std::unordered_map<std::uint64_t, DiskEntry> disk_;
    std::size_t hits_ = 0, misses_ = 0;
};

// One level at a fixed footprint, as `like` would encode it (its role, sRGB and profile); no gate, no cache.
Result<std::vector<std::uint8_t>> encode_quest_level(const QuestSourceTexture& like, const QuestSourceLevel&, Footprint,
                                                     AstcPreset = AstcPreset::Medium);
// A level's texels in a raw Quest word (0, 14, 15, 32 or 47), as encode_for_quest keeps a raw texture.
std::vector<std::uint8_t> quest_raw_texels(const QuestSourceLevel&, std::uint32_t word);
// astcenc compressions this process has run (cache hits excluded): the "never re-encodes" checks count with it.
std::uint64_t quest_encode_calls() noexcept;

// Mutants for the must-fail runs (quest_texture_step_tests); every flag is off in the product.
struct QuestEncodeTestSeams {
    std::atomic<bool> key_ignores_override{false};   // quest_encode_key leaves the override row out
    std::atomic<bool> cap_reencodes{false};          // apply_texture_cap re-encodes a mipped texture
    std::atomic<bool> probe_keeps_pc_format{false};  // quest_probe_set leaves the PC cube format word
    std::atomic<bool> full_ladder{false};            // the old policy: every trial footprint in turn, Medium, one thread
};
QuestEncodeTestSeams& quest_encode_test_seams() noexcept;

// Refuses QUEST.TEXTURE.SOURCE (no levels, or pixels that do not match the stated size) and
// QUEST.TEXTURE.ENCODE (astcenc refused).
Result<QuestEncodedTexture> encode_for_quest(const QuestSourceTexture&, const QuestEncodeOptions& = {});
// A level's texture set on a pool of `workers` threads (0: background_workers()), one astcenc thread per texture.
std::vector<Result<QuestEncodedTexture>> encode_textures_for_quest(std::span<const QuestSourceTexture>,
                                                                   const QuestEncodeOptions& = {}, unsigned workers = 0);
// Level 0 encoded at `footprint` and judged by the role's gate (the measurement tool's entry point).
Result<GateMeasure> measure_footprint(const QuestSourceTexture&, Footprint, AstcPreset);

// One export-report row per texture: name, PC size, footprint, error and why.
std::string quest_texture_report_header();
std::string quest_texture_report_row(const QuestSourceTexture&, const QuestEncodedTexture&);

}  // namespace echo::quest
