// F7 textures and the texture half of the F16 budget for a Quest export (QUEST_EXPORT_DESIGN §4 C3).
#include <echo/quest/steps_texture.hpp>

#include <echo/codecs/bc_decode.hpp>
#include <echo/codecs/bc_encoder.hpp>
#include <echo/codecs/probe_resource.hpp>
#include <echo/codecs/texture_resource.hpp>
#include <echo/codecs/texture_streaming.hpp>
#include <echo/foundation/id_name.hpp>
#include <echo/foundation/worker_pool.hpp>
#include <echo/quest/steps_smalldiff.hpp>
#include <echo/quest/texture_quest_format.hpp>
#include <echo/quest/texture_quest_import.hpp>

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <numbers>
#include <unordered_map>
#include <unordered_set>

#include "steps_common.hpp"

namespace echo::quest {
namespace {

using detail::IdSubject;

static_assert(kEmitCancelled == kQuestEncodeCancelled);
static_assert(kQuestEncodeCacheBytes == (8ull << 30), "QuestEncodeCache's default size is the design's");

constexpr u64 kTexturePoolBytes = 2ull << 30;
constexpr unsigned kMaxTextureWorkers = 8;
constexpr u64 kSplitTexels = 2048 * 2048;   // from here a texture encodes alone, its blocks split across the workers
constexpr std::size_t kNone = ~std::size_t{0};
constexpr std::string_view kCapDroppedLevel = "QUEST.TEXTURE.CAP_DROPPED_LEVEL";

u64 texture_type() {
    static const u64 t = detail::family_type_hash("cgtextureresource");
    return t;
}
u64 texture_gpu_type() {
    static const u64 t = detail::family_type_hash("cgtextureresource", true);
    return t;
}
u64 packfile_type() {
    static const u64 t = detail::family_type_hash("RawTexturePackfile");
    return t;
}
u64 streaming_list_type() {
    static const u64 t = detail::family_type_hash("CGTextureStreamingResource");
    return t;
}

Status blocking(std::string_view code, std::string message, std::string subject) {
    return detail::blocking(std::string(code), std::move(message), std::move(subject));
}

u32 read_u32(std::span<const u8> b, std::size_t at) {
    u32 v = 0;
    if (at + 4 <= b.size()) std::memcpy(&v, b.data() + at, 4);
    return v;
}
void write_u32(std::vector<u8>& b, std::size_t at, u32 v) { std::memcpy(b.data() + at, &v, 4); }
void write_i64(std::vector<u8>& b, std::size_t at, std::int64_t v) { std::memcpy(b.data() + at, &v, 8); }

std::string dxgi_name(u32 dxgi) {
    switch (dxgi) {
        case 10: return "RGBA16F";
        case 26: return "R11G11B10F";
        case 28: return "RGBA8";
        case 29: return "RGBA8 sRGB";
        case 61: return "R8";
        case 71: return "BC1";
        case 72: return "BC1 sRGB";
        case 77: return "BC3";
        case 78: return "BC3 sRGB";
        case 80: return "BC4";
        case 83: return "BC5";
        case 95: return "BC6H";
        case 98: return "BC7";
        case 99: return "BC7 sRGB";
        case 87: return "BGRA8";
        case 91: return "BGRA8 sRGB";
        default: return "DXGI " + std::to_string(dxgi);
    }
}

std::string quest_format_text(Footprint fp, u32 word) {
    if (!fp.raw()) return "ASTC " + footprint_name(fp) + (quest_word_srgb(word) ? " sRGB" : "");
    switch (word) {
        case kQuestRawR8: return "raw R8";
        case kQuestRawRgba8: return "raw BGRA8";
        case kQuestRawRgba8Srgb: return "raw BGRA8 sRGB";
        case kQuestRawRgba16F: return "raw RGBA16F";
        case kQuestRawR11G11B10F: return "raw R11G11B10F";
        default: return "raw word " + std::to_string(word);
    }
}

std::string size_text(u32 w, u32 h) { return std::to_string(w) + "x" + std::to_string(h); }

std::string gate_text(const QuestEncodedTexture& e, TextureRole role) {
    if (e.kept_raw) return "exact";
    char text[96];
    if (role == TextureRole::Normal)
        std::snprintf(text, sizeof text, "the Normal gate: mean %.2f deg, worst tile %.2f deg", e.measure.mean_angle_deg,
                      e.measure.worst_tile_angle_deg);
    else
        std::snprintf(text, sizeof text, "the %s gate: %.1f dB, worst tile %.1f dB", std::string(texture_role_name(role)).c_str(),
                      e.measure.psnr_db, e.measure.worst_tile_db);
    return text;
}

std::optional<u32> raw_word_bytes(u32 word) {
    switch (word) {
        case kQuestRawR8: return 1;
        case kQuestRawRgba8:
        case kQuestRawRgba8Srgb:
        case kQuestRawR11G11B10F: return 4;
        case kQuestRawRgba16F: return 8;
        default: return std::nullopt;
    }
}

// Accepts the forms a person or the texture browser writes: 0x-prefixed or bare hex, either case.
std::optional<u64> parse_texture_name(std::string_view s) {
    if (s.starts_with("0x") || s.starts_with("0X")) s.remove_prefix(2);
    u64 v = 0;
    if (s.empty() || s.size() > 16) return std::nullopt;
    const auto [end, ec] = std::from_chars(s.data(), s.data() + s.size(), v, 16);
    if (ec != std::errc{} || end != s.data() + s.size()) return std::nullopt;
    return v;
}

// ---- decoding the PC texels --------------------------------------------------------------------

u64 pc_image_bytes(u32 dxgi, u32 w, u32 h) {
    u32 bw = 0, bh = 0, bpb = 0;
    if (!codecs::dxgi_format_footprint(dxgi, bw, bh, bpb)) return 0;
    return u64((std::max(w, 1u) + bw - 1) / bw) * ((std::max(h, 1u) + bh - 1) / bh) * bpb;
}

bool decode_layer(u32 dxgi, TextureRole role, std::span<const u8> bytes, u32 w, u32 h, QuestSourceLevel& lv, std::string& error) {
    lv = QuestSourceLevel{w, h, {}, {}};
    const std::size_t n = std::size_t(w) * h;
    const bool hdr = role == TextureRole::Hdr;
    if (bytes.size() < pc_image_bytes(dxgi, w, h)) {
        error = "a " + size_text(w, h) + " level holds " + std::to_string(bytes.size()) + " bytes";
        return false;
    }
    u32 bw = 0, bh = 0, bpb = 0;
    codecs::dxgi_format_footprint(dxgi, bw, bh, bpb);
    if (bw == 4) {
        const u32 pw = (w + 3) / 4 * 4, ph = (h + 3) / 4 * 4;
        std::vector<f32> rgba;
        if (Status s = codecs::decode_bc(dxgi, bytes.first(std::size_t(pc_image_bytes(dxgi, w, h))), pw, ph, rgba); !s.ok()) {
            error = s.diagnostics().empty() ? "the block decoder refused it" : s.diagnostics().front().message;
            return false;
        }
        if (hdr) lv.rgba16f.resize(n * 4);
        else lv.rgba8.resize(n * 4);
        for (u32 y = 0; y < h; ++y)
            for (u32 x = 0; x < w; ++x)
                for (u32 c = 0; c < 4; ++c) {
                    const f32 v = rgba[(std::size_t(y) * pw + x) * 4 + c];
                    const std::size_t at = (std::size_t(y) * w + x) * 4 + c;
                    if (hdr) lv.rgba16f[at] = codecs::float_to_half(v);
                    else lv.rgba8[at] = static_cast<u8>(std::lround(std::clamp(v, 0.0f, 1.0f) * 255.0f));
                }
        return true;
    }
    const u8* src = bytes.data();
    switch (dxgi) {
        case 87:
        case 91:
            lv.rgba8.resize(n * 4);
            for (std::size_t i = 0; i < n; ++i) {
                lv.rgba8[i * 4 + 0] = src[i * 4 + 2];
                lv.rgba8[i * 4 + 1] = src[i * 4 + 1];
                lv.rgba8[i * 4 + 2] = src[i * 4 + 0];
                lv.rgba8[i * 4 + 3] = src[i * 4 + 3];
            }
            return true;
        case 28:
        case 29: lv.rgba8.assign(src, src + n * 4); return true;
        case 61:
            lv.rgba8.assign(n * 4, 0);
            for (std::size_t i = 0; i < n; ++i) lv.rgba8[i * 4] = src[i], lv.rgba8[i * 4 + 3] = 255;
            return true;
        case 10:
            lv.rgba16f.resize(n * 4);
            std::memcpy(lv.rgba16f.data(), src, n * 8);
            return true;
        case 26:
            lv.rgba16f.resize(n * 4);
            for (std::size_t i = 0; i < n; ++i) {
                u32 bits;
                std::memcpy(&bits, src + i * 4, 4);
                unpack_r11g11b10f(bits, &lv.rgba16f[i * 4]);
                lv.rgba16f[i * 4 + 3] = 0x3C00;
            }
            return true;
        default: error = "PC format " + dxgi_name(dxgi) + " has no Quest decode"; return false;
    }
}

// A baked glow picture. Quest stores all 216 it shares with PC as linear 8x8 ASTC with light over 1 cut to 1; the
// light maps are the only other BC6H textures, and they are arrays.
bool baked_glow(u32 dxgi, u32 slices) {
    constexpr u32 kBc6hUf16 = 95;
    return dxgi == kBc6hUf16 && slices <= 1;
}

struct StreamedLevel {
    u32 level = ~0u;   // set once the texture's header places it
    u64 asset = 0;
    std::size_t group = 0, row = 0;
    std::span<const u8> bytes;   // the row's bytes, or the level read for this texture; set in run_job
};

// Every 2-D layer of every level, slice-major then depth, into `src` (layer 0 in levels, the rest in layers).
bool decode_source(const codecs::TextureResource& pc, std::span<const StreamedLevel> streamed, QuestSourceTexture& src, std::string& error) {
    for (u32 level = 0; level < pc.total_mips; ++level) {
        const u32 w = std::max(1u, pc.full_width >> level), h = std::max(1u, pc.full_height >> level);
        const u64 one = pc_image_bytes(pc.dxgi_format, w, h);
        if (one == 0) {
            error = "PC format " + dxgi_name(pc.dxgi_format) + " has no block size";
            return false;
        }
        std::vector<std::span<const u8>> parts;
        if (const auto it = std::ranges::find(streamed, level, &StreamedLevel::level); it != streamed.end()) {
            const std::span<const u8> bytes = it->bytes;
            if (bytes.empty() || bytes.size() % one != 0) {
                error = "streamed level " + std::to_string(level) + " (" + id_name(it->asset, IdKind::Texture) + ") is not a whole number of " + size_text(w, h) + " images";
                return false;
            }
            for (std::size_t at = 0; at < bytes.size(); at += one) parts.emplace_back(bytes.data() + at, one);
        } else {
            const u32 resident = level - (pc.total_mips - pc.res_mips);
            for (std::size_t i = 0; i < pc.images.size(); ++i) {
                const codecs::TextureImage& img = pc.images[i];
                if (img.level != resident) continue;
                if (img.width != w || img.height != h || img.bytes < one * std::max(1u, img.depth)) {
                    error = "resident image " + std::to_string(i) + " is not a " + size_text(w, h) + " level";
                    return false;
                }
                for (u32 k = 0; k < std::max(1u, img.depth); ++k) parts.emplace_back(pc.image_data(i) + k * one, one);
            }
        }
        if (parts.empty()) {
            error = "level " + std::to_string(level) + " is neither resident nor streamed";
            return false;
        }
        if (level == 0) src.layers.resize(parts.size() - 1);
        if (parts.size() > src.layers.size() + 1 || (level > 0 && parts.size() > 1 && src.layers[parts.size() - 2].size() != level)) {
            error = "level " + std::to_string(level) + " holds more layers than the level above it";
            return false;
        }
        for (std::size_t j = 0; j < parts.size(); ++j) {
            QuestSourceLevel lv;
            if (!decode_layer(pc.dxgi_format, src.role, parts[j], w, h, lv, error)) return false;
            (j == 0 ? src.levels : src.layers[j - 1]).push_back(std::move(lv));
        }
    }
    return true;
}

// The fields transform_texture reads, with the `n` largest levels gone (a max-size override).
codecs::TextureResource without_leading_levels(const codecs::TextureResource& pc, u32 n) {
    codecs::TextureResource t;
    std::copy(std::begin(pc.streamed_mip_asset), std::end(pc.streamed_mip_asset), std::begin(t.streamed_mip_asset));
    std::copy(std::begin(pc.mip_size), std::end(pc.mip_size), std::begin(t.mip_size));
    t.gpu_stream = pc.gpu_stream;
    t.full_width = pc.full_width;
    t.full_height = pc.full_height;
    t.total_mips = pc.total_mips;
    t.array_size = pc.array_size;
    t.reserved212 = pc.reserved212;
    t.dxgi_format = pc.dxgi_format;
    t.is_srgb = pc.is_srgb;
    t.is_array = pc.is_array;
    t.is_volume = pc.is_volume;
    t.res_width = pc.res_width;
    t.res_height = pc.res_height;
    t.res_mips = pc.res_mips;
    t.payload_size = pc.payload_size;
    t.linear_size = pc.linear_size;
    t.rec252 = pc.rec252;
    t.images = pc.images;
    if (n == 0) return t;
    const u32 total = pc.total_mips - n;
    for (u32 slot = total; slot < pc.total_mips; ++slot) {
        t.mip_size[slot] = 0xFFFFFFFFu;
        t.streamed_mip_asset[slot] = -1;
    }
    t.full_width = std::max(1u, pc.full_width >> n);
    t.full_height = std::max(1u, pc.full_height >> n);
    t.total_mips = total;
    const u32 streamed = pc.total_mips - pc.res_mips;
    if (n > streamed) {
        const u32 gone = n - streamed;
        std::erase_if(t.images, [&](const codecs::TextureImage& img) { return img.level < gone; });
        for (codecs::TextureImage& img : t.images) img.level -= gone;
        t.res_mips = total;
        t.res_width = t.full_width;
        t.res_height = t.full_height;
    }
    return t;
}

// ---- light maps ---------------------------------------------------------------------------------

// The PC light map holds four or five slices for each set of surfaces, and its shader reads slice 4 * set or 5 * set and
// on. The Quest shader reads slice `set` once and multiplies by it, so its light map holds one slice of light per set.
constexpr std::size_t kTapSlices = 5;   // light from five directions; kLobeSlices is the other form
// The PC shader's own weights for a flat normal: 0.865975976 times each direction's height (bakes/gi_fit.hpp).
constexpr std::array<float, kTapSlices> kFlatTapWeights{0.0865975976f, 0.2597927928f, 0.4329879880f, 0.6061831832f, 0.7793783784f};
// The PC shader divides the light by pi; the Quest shader shows the texel as it is.
constexpr float kLightPerTexel = std::numbers::inv_pi_v<float>;

// The PC shader's light on a surface facing `normal` (bakes/gi_fit.hpp, gi4_evaluate): `average` is slice 0 and `toward`
// the direction the light comes from, the longer the more of it does.
float lobe_light(float average, const Vec3& toward, const Vec3& normal) {
    const float r = std::hypot(toward.x, toward.y, toward.z);
    if (!(average > 0) || r == 0) return average;
    const float floor = (1 - r) / (1 + r), height = (toward.x * normal.x + toward.y * normal.y + toward.z * normal.z) / r;
    return average * ((1 - floor) * (2 * r + 2) * std::pow(std::abs(height + 1) / 2, 2 * r + 1) + floor);
}

// Which way the surface on a level's texel of one set faces, or nothing when no surface uses the set.
std::optional<Vec3> facing_at(const LightMapFacing* facing, std::size_t set, const QuestSourceLevel& level, std::size_t texel) {
    if (facing == nullptr) return std::nullopt;
    const std::size_t x = (texel % level.width) * facing->width / level.width, y = (texel / level.width) * facing->height / level.height;
    const std::size_t at = (set * facing->height + y) * facing->width + x;
    if (at >= facing->faces.size() || facing->faces[at] == std::array<std::int8_t, 3>{}) return std::nullopt;
    const auto& [nx, ny, nz] = facing->faces[at];
    const float length = std::hypot(float(nx), float(ny), float(nz));
    return Vec3{nx / length, ny / length, nz / length};
}

// The light on the surface itself, without a normal map. The four-slice form holds the average light and, per colour,
// the direction it comes from in world space, so it needs to know which way the surface faces; without that the
// average is all it tells.
void light_only(std::vector<std::vector<QuestSourceLevel>>& layers, std::size_t sets, const LightMapFacing* facing) {
    const std::size_t per_set = layers.size() / sets;
    for (std::size_t set = 0; set < sets; ++set) {
        std::vector<QuestSourceLevel> light = std::move(layers[set * per_set]);
        for (std::size_t level = 0; level < light.size(); ++level) {
            std::vector<u16>& out = light[level].rgba16f;
            const auto slice = [&](std::size_t n, std::size_t i) { return codecs::half_to_float(layers[set * per_set + n][level].rgba16f[i]); };
            for (std::size_t i = 0; i < out.size(); ++i) {
                if (i % 4 == 3) continue;
                float sum = codecs::half_to_float(out[i]);
                if (per_set == kTapSlices) {
                    sum *= kFlatTapWeights[0];
                    for (std::size_t tap = 1; tap < kTapSlices; ++tap) sum += kFlatTapWeights[tap] * slice(tap, i);
                } else if (const std::optional<Vec3> normal = facing_at(facing, set, light[level], i / 4)) {
                    sum = lobe_light(sum, {2 * slice(3, i) - 1, 2 * slice(1, i) - 1, 2 * slice(2, i) - 1}, *normal);
                }
                out[i] = codecs::float_to_half(sum * kLightPerTexel);
            }
        }
        layers[set] = std::move(light);
    }
    layers.resize(sets);
}

// `sets` when `slices` is a PC light map's count for that many sets; else nothing, and the texture ships as it is.
std::optional<u32> light_only_slices(std::optional<u32> sets, u32 slices) {
    if (!sets || *sets == 0 || (slices != *sets * kLobeSlices && slices != *sets * kTapSlices)) return std::nullopt;
    return sets;
}

codecs::TextureResource with_slices(const codecs::TextureResource& pc, u32 slices) {
    codecs::TextureResource t = without_leading_levels(pc, 0);
    for (u32& size : t.mip_size)
        if (size != 0xFFFFFFFFu) size = size / pc.array_size * slices;
    t.array_size = slices;
    std::erase_if(t.images, [&](const codecs::TextureImage& img) { return img.slice >= slices; });
    return t;
}

// Level `level`'s blocks of every layer that reaches it, layer order.
std::vector<u8> level_blocks(const QuestEncodedTexture& enc, u32 level, std::size_t first_layer, std::size_t layers) {
    std::vector<u8> out;
    for (std::size_t j = first_layer; j < first_layer + layers; ++j) {
        const auto& chain = j == 0 ? enc.levels : enc.layer_levels[j - 1];
        if (level < chain.size()) out.insert(out.end(), chain[level].begin(), chain[level].end());
    }
    return out;
}

struct BuiltTexture {
    QuestTextureFiles files;
    std::vector<std::pair<u64, std::vector<u8>>> packfiles;   // streamed level asset -> its Quest blocks
};

Result<BuiltTexture> build_container(const codecs::TextureResource& pc, const QuestEncodedTexture& enc) {
    const codecs::TextureResource t = without_leading_levels(pc, enc.levels_dropped);
    const bool astc = !enc.footprint.raw();
    QuestTextureRules rules;
    rules.formats = {QuestFormatRule{pc.dxgi_format, enc.quest_format, astc ? enc.footprint.w : 1u, astc ? enc.footprint.h : 1u,
                                     astc ? 16u : enc.bytes_per_block, "Quest export"}};
    // Stock pads only to its own 4x4 and 8x8 blocks; padding a 1024 to 1026 for 6x6 would stretch the PC pixels.
    rules.block_aligned_dims = !astc || enc.footprint.w == 4 || enc.footprint.w == 8;
    Result<QuestTexture> qt = transform_texture(t, rules);
    if (!qt.ok()) return Result<BuiltTexture>(std::vector<Diagnostic>(qt.diagnostics().begin(), qt.diagnostics().end()));

    const u32 first_resident = t.total_mips - t.res_mips;
    std::vector<std::vector<u8>> images;
    images.reserve(t.images.size());
    for (const codecs::TextureImage& img : t.images) {
        const std::size_t depth = std::max(1u, img.depth);
        images.push_back(level_blocks(enc, first_resident + img.level, img.slice * depth, depth));
    }
    std::vector<std::span<const u8>> spans(images.begin(), images.end());
    Result<QuestTextureFiles> files = write_quest_texture(qt.value(), spans);
    if (!files.ok()) return Result<BuiltTexture>(std::vector<Diagnostic>(files.diagnostics().begin(), files.diagnostics().end()));

    BuiltTexture out{std::move(files.value()), {}};
    const std::size_t layers = 1 + enc.layer_levels.size();
    for (const QuestStreamedLevel& s : qt.value().streamed) {
        const u32 level = t.total_mips - 1 - s.slot;
        Result<std::vector<u8>> pack = write_quest_packfile(s, level_blocks(enc, level, 0, layers));
        if (!pack.ok()) return Result<BuiltTexture>(std::vector<Diagnostic>(pack.diagnostics().begin(), pack.diagnostics().end()));
        out.packfiles.emplace_back(s.asset, std::move(pack.value()));
    }
    return out;
}

// ---- the cap on Quest bytes ---------------------------------------------------------------------

constexpr std::size_t kIdsAt = 0, kSizesAt = 128, kWidthAt = 196, kHeightAt = 200, kTotalAt = 204, kResWidthAt = 232,
                      kResHeightAt = 236, kResMipsAt = 240, kPayloadAt = 244;

struct QuestBlockShape {
    u32 bw = 1, bh = 1, bpb = 1;
    std::optional<Footprint> astc;
    u64 bytes(u32 w, u32 h) const { return u64((std::max(w, 1u) + bw - 1) / bw) * ((std::max(h, 1u) + bh - 1) / bh) * bpb; }
};

std::optional<QuestBlockShape> block_shape(u32 word) {
    if (const std::optional<Footprint> fp = quest_word_footprint(word)) return QuestBlockShape{fp->w, fp->h, 16, fp};
    if (const std::optional<u32> bpp = raw_word_bytes(word)) return QuestBlockShape{1, 1, *bpp, std::nullopt};
    return std::nullopt;
}

EmitRow* find_row(EmitGroup& group, u64 type) {
    const auto it = std::ranges::find(group, type, &EmitRow::type);
    return it == group.end() ? nullptr : &*it;
}

QuestSourceLevel half_size(const QuestSourceLevel& in) {
    QuestSourceLevel out{std::max(1u, in.width / 2), std::max(1u, in.height / 2), {}, {}};
    const bool half = !in.rgba16f.empty();
    (half ? out.rgba16f.resize(std::size_t(out.width) * out.height * 4) : out.rgba8.resize(std::size_t(out.width) * out.height * 4));
    for (u32 y = 0; y < out.height; ++y)
        for (u32 x = 0; x < out.width; ++x)
            for (u32 c = 0; c < 4; ++c) {
                float sum = 0;
                for (u32 dy = 0; dy < 2; ++dy)
                    for (u32 dx = 0; dx < 2; ++dx) {
                        const std::size_t at = (std::size_t(std::min(y * 2 + dy, in.height - 1)) * in.width + std::min(x * 2 + dx, in.width - 1)) * 4 + c;
                        sum += half ? codecs::half_to_float(in.rgba16f[at]) : float(in.rgba8[at]);
                    }
                const std::size_t to = (std::size_t(y) * out.width + x) * 4 + c;
                if (half) out.rgba16f[to] = codecs::float_to_half(sum / 4);
                else out.rgba8[to] = static_cast<u8>(std::lround(sum / 4));
            }
    return out;
}

// A one-level texture has no smaller level to fall back to, so it is decoded, halved and encoded again.
Status resample_single_level(EmitRow& cpu, EmitRow* gpu, const QuestTextureHeader& h, const QuestBlockShape& shape, u32 to_dim) {
    const detail::IdSubject subject{cpu.name, IdKind::Texture};
    if (h.slices() != 1 || h.is_volume || h.res_mips != h.total_mips)
        return blocking("QUEST.TEXTURE.CAP", "only a single resident 2-D level is resampled", subject);
    std::vector<u8>& payload_row = h.gpu_stream && gpu ? gpu->bytes : cpu.bytes;
    const std::size_t payload_at = h.gpu_stream ? 0 : kQuestTextureHeaderBytes;
    const u32 top_w = std::max(1u, h.width >> (h.total_mips - 1)), top_h = std::max(1u, h.height >> (h.total_mips - 1));
    const u64 top_bytes = shape.bytes(top_w, top_h);
    if (payload_row.size() < payload_at + top_bytes) return blocking("QUEST.TEXTURE.CAP", "the payload is shorter than its level", subject);
    const std::span<const u8> top(payload_row.data() + payload_at, std::size_t(top_bytes));

    QuestSourceLevel lv;
    if (shape.astc) {
        Result<QuestSourceLevel> dec = decode_quest_astc(top, *shape.astc, quest_word_srgb(h.quest_format), top_w, top_h);
        if (!dec.ok()) return Status(std::vector<Diagnostic>(dec.diagnostics().begin(), dec.diagnostics().end()));
        lv = std::move(dec.value());
    } else {
        lv = QuestSourceLevel{top_w, top_h, {}, {}};
        const std::size_t n = std::size_t(top_w) * top_h;
        if (h.quest_format == kQuestRawRgba16F) {
            lv.rgba16f.resize(n * 4);
            std::memcpy(lv.rgba16f.data(), top.data(), n * 8);
        } else if (h.quest_format == kQuestRawR11G11B10F) {
            lv.rgba16f.resize(n * 4);
            for (std::size_t i = 0; i < n; ++i) {
                u32 bits;
                std::memcpy(&bits, top.data() + i * 4, 4);
                unpack_r11g11b10f(bits, &lv.rgba16f[i * 4]);
                lv.rgba16f[i * 4 + 3] = 0x3C00;
            }
        } else if (h.quest_format == kQuestRawR8) {
            lv.rgba8.assign(n * 4, 0);
            for (std::size_t i = 0; i < n; ++i) lv.rgba8[i * 4] = top[i], lv.rgba8[i * 4 + 3] = 255;
        } else {
            lv.rgba8.resize(n * 4);
            for (std::size_t i = 0; i < n; ++i)
                for (u32 c = 0; c < 4; ++c) lv.rgba8[i * 4 + c] = top[i * 4 + (c < 3 ? 2 - c : 3)];
        }
    }
    while (std::max(lv.width, lv.height) > to_dim && std::max(lv.width, lv.height) > 1) lv = half_size(lv);

    std::vector<u8> blocks;
    if (shape.astc) {
        const bool srgb = quest_word_srgb(h.quest_format);
        const QuestSourceTexture like{id_name(subject.id, subject.kind), 0, srgb, srgb ? TextureRole::Color : TextureRole::Data, {}, {}};
        Result<std::vector<u8>> enc = encode_quest_level(like, lv, *shape.astc);
        if (!enc.ok()) return Status(std::vector<Diagnostic>(enc.diagnostics().begin(), enc.diagnostics().end()));
        blocks = std::move(enc.value());
    } else {
        blocks = quest_raw_texels(lv, h.quest_format);
    }
    const bool pad = !shape.astc || shape.astc->w == 4 || shape.astc->w == 8;
    const u32 w = pad ? (lv.width + shape.bw - 1) / shape.bw * shape.bw : lv.width;
    const u32 hh = pad ? (lv.height + shape.bh - 1) / shape.bh * shape.bh : lv.height;

    std::vector<u8> header(cpu.bytes.begin(), cpu.bytes.begin() + kQuestTextureHeaderBytes);
    for (u32 slot = 0; slot < 16; ++slot) {
        write_i64(header, kIdsAt + 8 * slot, -1);
        write_u32(header, kSizesAt + 4 * slot, slot == 0 && h.mip_size[0] != 0xFFFFFFFFu ? u32(blocks.size()) : 0xFFFFFFFFu);
    }
    for (const auto [at, v] : {std::pair{kWidthAt, w}, {kHeightAt, hh}, {kTotalAt, 1u}, {kResWidthAt, w}, {kResHeightAt, hh},
                               {kResMipsAt, 1u}, {kPayloadAt, u32(blocks.size())}})
        write_u32(header, at, v);
    if (h.gpu_stream && gpu) {
        cpu.bytes = std::move(header);
        gpu->bytes = std::move(blocks);
    } else {
        header.insert(header.end(), blocks.begin(), blocks.end());
        cpu.bytes = std::move(header);
    }
    return {};
}

// ---- the per-texture job ------------------------------------------------------------------------

enum class Outcome : u8 { Encoded, Planned, Unreadable, Cancelled };

struct TextureJob {
    std::size_t group = 0, cpu = 0, gpu = kNone;
    u64 name = 0;
    std::vector<StreamedLevel> streamed;
    // results
    Outcome outcome = Outcome::Unreadable;
    std::string reason, original, replacement, gate;
    bool cached = false;
    unsigned threads = 1;   // astcenc workers for its encode
    u32 levels_dropped = 0, max_size = 0;
    bool below_gate = false;   // a baked glow that loses visible detail at the compression Quest needs
    std::optional<std::pair<u32, u32>> capped;   // the size the project cap left
    EmitGroup rows;                              // Quest bytes: texture, GPU stream, streamed levels (Win10 types)
    std::vector<u64> left_out_packfiles;         // streamed levels no longer referenced
    std::optional<u64> unreadable_stock_level;   // read_streamed_level failed: the export stops
    std::optional<BudgetTexture> budget;
    std::vector<Diagnostic> park_failed;
};

struct JobInputs {
    std::span<EmitGroup> groups;
    const TextureStepInputs& in;
    const std::unordered_map<u64, QuestTextureOverride>& overrides;   // by texture name hash
};

void run_job(TextureJob& job, const JobInputs& ji) {
    const EmitRow& cpu = ji.groups[job.group][job.cpu];
    const std::string texture_name = id_name(job.name, IdKind::Texture);
    static const std::vector<u8> no_gpu;
    const std::vector<u8>& gpu = job.gpu == kNone ? no_gpu : ji.groups[job.group][job.gpu].bytes;
    if (QuestEmitProgress* p = ji.in.progress; p && p->cancel.load(std::memory_order_relaxed)) {
        job.outcome = Outcome::Cancelled;
        return;
    }
    auto unreadable = [&](std::string why) {
        job.outcome = Outcome::Unreadable;
        job.reason = std::move(why);
        for (const StreamedLevel& s : job.streamed) job.left_out_packfiles.push_back(s.asset);
    };

    codecs::TextureReader reader;
    std::string error;
    if (job.gpu == kNone) return unreadable("it has no GPU stream row");
    if (!reader.decode(cpu.bytes, gpu, error)) return unreadable("the PC texture does not decode: " + error);
    const codecs::TextureResource& pc = reader.resource();
    std::vector<std::vector<u8>> loaded;   // stock levels read for this texture alone; freed when it is done
    for (StreamedLevel& s : job.streamed) {
        s.bytes = ji.groups[s.group][s.row].bytes;
        if (!s.bytes.empty() || !ji.in.read_streamed_level) continue;
        Result<std::vector<u8>> read = ji.in.read_streamed_level(s.asset);
        if (!read.ok()) {
            job.unreadable_stock_level = s.asset;
            return unreadable("streamed level " + id_name(s.asset, IdKind::Texture) + " cannot be read");
        }
        s.bytes = loaded.emplace_back(std::move(read.value()));
    }
    job.original = dxgi_name(pc.dxgi_format) + " " + size_text(pc.full_width, pc.full_height) + ", " + std::to_string(pc.total_mips) +
                   (pc.total_mips == 1 ? " level" : " levels");
    if (!job.streamed.empty() || pc.res_mips < pc.total_mips) {
        for (u32 level = 0; level < pc.total_mips; ++level) {
            u64 asset = 0;
            u32 bytes = 0;
            if (!pc.streamed_asset_for_level(level, asset, bytes)) continue;
            const auto it = std::ranges::find(job.streamed, asset, &StreamedLevel::asset);
            if (it == job.streamed.end()) return unreadable("streamed level " + std::to_string(level) + " (" + id_name(asset, IdKind::Texture) + ") is not in the export");
            it->level = level;
            if (it->bytes.size() != bytes)
                return unreadable("streamed level " + std::to_string(level) + " is " + std::to_string(it->bytes.size()) +
                                  " bytes, its header says " + std::to_string(bytes));
        }
    }
    for (const StreamedLevel& s : job.streamed)
        if (s.level == ~0u) job.left_out_packfiles.push_back(s.asset);   // named in a resident slot: no level reads it
    std::erase_if(job.streamed, [](const StreamedLevel& s) { return s.level == ~0u; });
    std::ranges::sort(job.streamed, {}, &StreamedLevel::level);

    const auto ov = ji.overrides.find(job.name);
    const QuestTextureOverride* override_row = ov == ji.overrides.end() ? nullptr : &ov->second;
    QuestTextureOverrides job_override;   // the encoder finds this texture's row by src.name
    if (override_row) job_override.emplace(texture_name, *override_row);
    std::optional<u32> light_sets;
    if (ji.in.lightmap_sets != nullptr)
        if (const auto sets = ji.in.lightmap_sets->find(job.name); sets != ji.in.lightmap_sets->end())
            light_sets = light_only_slices(sets->second, pc.array_size);

    // Baked light is uncompressed in every stock Quest level: blocks pad a volume's sides to 4, which shifts its light,
    // and hold a dark light map in 8 bits.
    const bool baked_light = light_sets || (pc.is_volume && texture_role_of(pc.dxgi_format) == TextureRole::Hdr);
    const bool glow = baked_glow(pc.dxgi_format, pc.array_size) && !baked_light;
    if (glow || baked_light) {
        QuestTextureOverride& row = job_override[texture_name];
        if (baked_light) row.footprint = kRawFootprint;
        else if (!row.footprint) row.footprint = stock_footprint(pc.dxgi_format);
        override_row = &row;
    }
    job.max_size = override_row ? override_row->max_size : 0;
    QuestEncodeOptions options = ji.in.encode;
    options.cache = nullptr;   // the source-keyed entry below holds the whole result
    options.overrides = &job_override;
    options.threads = job.threads;
    options.cancel = ji.in.progress ? &ji.in.progress->cancel : nullptr;

    const LightMapFacing* facing = nullptr;
    if (light_sets && pc.array_size == *light_sets * kLobeSlices && ji.in.light_map_facing != nullptr)
        if (const auto at = ji.in.light_map_facing->find(job.name); at != ji.in.light_map_facing->end()) facing = &at->second;

    std::vector<std::span<const u8>> source{cpu.bytes, gpu};
    static constexpr std::string_view kLightOnly = "light map, light only, over pi";   // the pixels encoded differ from the PC bytes
    if (light_sets) source.emplace_back(reinterpret_cast<const u8*>(kLightOnly.data()), kLightOnly.size());
    if (facing != nullptr) source.emplace_back(reinterpret_cast<const u8*>(facing->faces.data()), facing->faces.size() * 3);
    for (const StreamedLevel& s : job.streamed) source.emplace_back(s.bytes);
    QuestEncodeCache* cache = ji.in.encode.cache;
    const QuestEncodeKey key = quest_encode_key(source, options, override_row);
    std::optional<QuestEncodedTexture> enc = cache ? cache->find_texture(key) : std::nullopt;
    job.cached = enc.has_value();

    QuestSourceTexture src;
    src.name = texture_name;
    src.pc_dxgi = pc.dxgi_format;
    src.srgb = codecs::dxgi_format_is_srgb(pc.dxgi_format);
    src.role = texture_role_of(pc.dxgi_format);
    if (ji.in.mode == EmitMode::Plan && !enc) {
        job.outcome = Outcome::Planned;
        job.replacement = "ASTC at full PC size";
        job.gate = "the footprint is chosen when the export encodes it";
        job.budget = planned_texture(cpu.bytes, light_sets);
        return;
    }
    if (!enc) {
        if (!decode_source(pc, job.streamed, src, error)) return unreadable(error);
        if (light_sets) {
            std::vector<std::vector<QuestSourceLevel>> layers = std::move(src.layers);
            layers.insert(layers.begin(), std::move(src.levels));
            light_only(layers, *light_sets, facing);
            src.levels = std::move(layers.front());
            layers.erase(layers.begin());
            src.layers = std::move(layers);
        }
        Result<QuestEncodedTexture> encoded = encode_for_quest(src, options);
        if (!encoded.ok()) {
            const auto& d = encoded.diagnostics();
            if (std::ranges::any_of(d, [](const Diagnostic& x) { return x.code == kQuestEncodeCancelled; })) {
                job.outcome = Outcome::Cancelled;
                return;
            }
            return unreadable("the Quest encoder refused it: " + (d.empty() ? std::string("no reason") : d.front().message));
        }
        enc = std::move(encoded.value());
        if (cache) cache->store_texture(key, *enc);
    }
    job.levels_dropped = enc->levels_dropped;
    job.replacement = quest_format_text(enc->footprint, enc->quest_format);
    const bool compressed_glow = glow && !enc->footprint.raw();
    job.below_gate = compressed_glow && !enc->measure.pass;
    job.gate = compressed_glow   ? "baked glow, compressed as stock Quest levels have it; light brighter than 1 is cut to 1"
               : enc->note.empty() ? gate_text(*enc, src.role)
                                   : enc->note;
    if (ji.in.mode == EmitMode::Plan) {
        job.outcome = Outcome::Planned;
        job.budget = planned_texture(cpu.bytes, light_sets);
        return;
    }

    Result<BuiltTexture> built = light_sets ? build_container(with_slices(pc, *light_sets), *enc) : build_container(pc, *enc);
    if (!built.ok()) return unreadable("its Quest container could not be built: " + built.diagnostics().front().message);
    job.rows.push_back(EmitRow{cpu.type, cpu.name, std::move(built.value().files.resource)});
    job.rows.push_back(EmitRow{ji.groups[job.group][job.gpu].type, job.name, std::move(built.value().files.gpu)});
    for (auto& [asset, bytes] : built.value().packfiles) job.rows.push_back(EmitRow{packfile_type(), asset, std::move(bytes)});
    for (const StreamedLevel& s : job.streamed)
        if (std::ranges::find(job.rows, s.asset, &EmitRow::name) == job.rows.end()) job.left_out_packfiles.push_back(s.asset);

    if (ji.in.texture_max_dim) {
        const u32 before_w = read_u32(job.rows.front().bytes, kWidthAt), before_h = read_u32(job.rows.front().bytes, kHeightAt);
        Status capped = apply_texture_cap(job.rows, *ji.in.texture_max_dim);
        if (!capped.ok()) return unreadable("the texture cap could not be applied: " + capped.diagnostics().front().message);
        for (const Diagnostic& d : capped.diagnostics())
            if (d.code == kCapDroppedLevel)
                if (d.subject_id != 0) job.left_out_packfiles.push_back(d.subject_id);
                else if (const std::optional<u64> id = parse_texture_name(d.subject)) job.left_out_packfiles.push_back(*id);
        const u32 w = read_u32(job.rows.front().bytes, kWidthAt), h = read_u32(job.rows.front().bytes, kHeightAt);
        if (w != before_w || h != before_h) job.capped = std::pair{w, h};
    }
    job.budget = budget_texture_from_header(job.rows.front().bytes);
    if (job.budget) {
        job.budget->footprint = enc->footprint;
        job.budget->block_bytes = enc->bytes_per_block;
        job.budget->sparsest = stock_footprint(pc.dxgi_format);
        job.budget->role = glow ? TextureRole::Color : src.role;
    }
    job.outcome = Outcome::Encoded;
}

u64 job_texels(const TextureJob& job, std::span<const EmitGroup> groups) {
    const std::vector<u8>& h = groups[job.group][job.cpu].bytes;
    return u64(read_u32(h, kWidthAt)) * read_u32(h, kHeightAt) * std::max(1u, read_u32(h, 208));
}

unsigned default_workers(std::span<const TextureJob> jobs, std::span<const std::size_t> picked, std::span<const EmitGroup> groups) {
    u64 largest = 1;
    for (const std::size_t i : picked) {
        const u32 dxgi = read_u32(groups[jobs[i].group][jobs[i].cpu].bytes, 216);
        const u64 bytes_per_texel = texture_role_of(dxgi) == TextureRole::Hdr ? 8 : 4;
        largest = std::max(largest, job_texels(jobs[i], groups) * bytes_per_texel * 4 / 3);
    }
    const u64 by_memory = std::max<u64>(1, kTexturePoolBytes / largest);
    return static_cast<unsigned>(std::max<u64>(1, std::min<u64>({background_workers(), kMaxTextureWorkers, by_memory, picked.size()})));
}

// Texture `id`'s name into one field of `e`, after `before`: the export's namer names it, or a hole stays that
// PlayJob::poll fills on the main thread, so a texture only the export found still gets its number (FWR-113).
void name_texture(ConversionEntry& e, ConversionEntry::Field field, std::string_view before, u64 id) {
    foundation::NamedText text;
    text << before;
    text.name(id, IdKind::Texture);
    std::move(text).into(name_hole_text(e, field), e.name_holes, field);
}

// The subject is texture `name`, or "this level" for an entry that names no texture.
ConversionEntry texture_entry(std::string_view code, u64 type, u64 name, std::string original, std::string replacement, std::string reason) {
    const EmitRow key{type, name, {}};
    const RuleCode* rule = find_rule_code(code);
    ConversionEntry e = detail::make_entry(code, Family::F7, name != 0 ? "" : "this level", key, std::move(original), std::move(replacement),
                                           std::move(reason), rule && rule->step == Step::Same);
    if (name != 0) {
        e.subject_id = name;
        e.subject_kind = IdKind::Texture;
        name_texture(e, ConversionEntry::Subject, "", name);
    }
    return e;
}

// The original is texture `named`'s name after `before`.
ConversionEntry texture_entry(std::string_view code, u64 type, u64 name, std::string_view before, u64 named, std::string replacement,
                              std::string reason) {
    ConversionEntry e = texture_entry(code, type, name, std::string(), std::move(replacement), std::move(reason));
    name_texture(e, ConversionEntry::Original, before, named);
    return e;
}

}  // namespace

Footprint stock_footprint(u32 pc_dxgi) {
    const auto rule = std::ranges::find(quest_format_rules(), pc_dxgi, &QuestFormatRule::pc_dxgi);
    if (rule == quest_format_rules().end() || rule->block_w == 1) return kRawFootprint;
    return Footprint{static_cast<u8>(rule->block_w), static_cast<u8>(rule->block_h)};
}

std::optional<BudgetTexture> planned_texture(std::span<const u8> pc_header, std::optional<u32> lightmap_sets) {
    std::optional<BudgetTexture> t = budget_texture_from_pc_header_astc4x4(pc_header);
    if (!t) return t;
    const u32 dxgi = read_u32(pc_header, 216), slices = std::max(1u, read_u32(pc_header, 208));
    const bool glow = baked_glow(dxgi, slices);
    t->role = glow ? TextureRole::Color : texture_role_of(dxgi);
    t->sparsest = stock_footprint(dxgi);
    if (const std::optional<u32> kept = light_only_slices(lightmap_sets, slices))
        for (u64& bytes : t->level_bytes) bytes = bytes / slices * *kept;
    if (t->role == TextureRole::Hdr) {   // light brighter than 1 stays uncompressed, and nearly all of it is
        constexpr u32 kTexelBytes = 4;
        t->footprint = kRawFootprint;
        t->block_bytes = kTexelBytes;
        for (u64& bytes : t->level_bytes) bytes *= kTexelBytes;
    }
    if (glow) {
        t->footprint = t->sparsest;
        for (std::size_t i = 0; i < t->level_bytes.size(); ++i) {
            const u32 across = std::max(1u, t->width >> i), down = std::max(1u, t->height >> i);
            t->level_bytes[i] = u64((across + 7) / 8) * ((down + 7) / 8) * t->block_bytes;
        }
    }
    return t;
}

Status run_texture_steps(std::span<EmitGroup> textures, const EmitContext&, ConversionReport& report, const TextureStepInputs& in,
                         std::vector<BudgetTexture>& budget_out) {
    std::unordered_map<u64, std::pair<std::size_t, std::size_t>> packfiles;   // asset -> (group, row)
    std::vector<TextureJob> jobs;
    std::vector<std::pair<std::size_t, std::size_t>> stray_gpu;
    for (std::size_t g = 0; g < textures.size(); ++g) {
        const EmitGroup& group = textures[g];
        for (std::size_t r = 0; r < group.size(); ++r) {
            if (group[r].type == packfile_type()) packfiles.emplace(group[r].name, std::pair{g, r});
            if (group[r].type != texture_type()) continue;
            TextureJob job;
            job.group = g;
            job.cpu = r;
            job.name = group[r].name;
            for (std::size_t s = 0; s < group.size(); ++s)
                if (group[s].type == texture_gpu_type() && group[s].name == group[r].name) job.gpu = s;
            jobs.push_back(std::move(job));
        }
        for (std::size_t r = 0; r < group.size(); ++r)
            if (group[r].type == texture_gpu_type() && std::ranges::none_of(group, [&](const EmitRow& x) { return x.type == texture_type() && x.name == group[r].name; }))
                stray_gpu.emplace_back(g, r);
    }

    // A streamed level belongs to the texture whose header names it; read the ids without a full decode.
    std::unordered_set<u64> claimed;
    for (TextureJob& job : jobs) {
        const std::vector<u8>& h = textures[job.group][job.cpu].bytes;
        if (h.size() < codecs::TextureResource::kPayloadStart) continue;
        for (u32 slot = 0; slot < codecs::TextureResource::kMaxMips; ++slot) {
            std::int64_t id = -1;
            std::memcpy(&id, h.data() + 8 * slot, 8);
            if (id == -1) continue;
            if (const auto it = packfiles.find(static_cast<u64>(id)); it != packfiles.end() && claimed.insert(it->first).second)
                job.streamed.push_back(StreamedLevel{~0u, it->first, it->second.first, it->second.second});
        }
    }

    std::unordered_map<u64, QuestTextureOverride> overrides;
    std::vector<std::string> unmatched_overrides;
    if (in.encode.overrides) {
        std::unordered_set<u64> names;
        for (const TextureJob& job : jobs) names.insert(job.name);
        const std::unordered_set<u64> probe_sets(in.probe_sets.begin(), in.probe_sets.end());
        for (const auto& [text, row] : *in.encode.overrides) {
            const std::optional<u64> name = parse_texture_name(text);
            if (name && names.contains(*name)) overrides[*name] = row;
            else if (!name || !probe_sets.contains(*name)) unmatched_overrides.push_back(text);
        }
        std::ranges::sort(unmatched_overrides);
    }

    if (in.progress) {
        in.progress->phase.store(static_cast<u8>(EmitPhase::Textures));
        in.progress->textures_total.fetch_add(static_cast<u32>(jobs.size()));
    }
    const JobInputs ji{textures, in, overrides};
    std::unordered_map<std::size_t, unsigned> gpu_readers;   // by group << 32 | row: a duplicate-named texture shares one
    for (const TextureJob& job : jobs)
        if (job.gpu != kNone) ++gpu_readers[job.group << 32 | job.gpu];
    // A Full export drops every job's PC rows after the step, so each job frees its own as soon as it is done.
    const auto free_inputs = [&](const TextureJob& job) {
        if (in.mode != EmitMode::Full || job.outcome == Outcome::Cancelled) return;
        std::vector<u8>().swap(textures[job.group][job.cpu].bytes);
        if (job.gpu != kNone && gpu_readers.at(job.group << 32 | job.gpu) == 1) std::vector<u8>().swap(textures[job.group][job.gpu].bytes);
        for (const StreamedLevel& s : job.streamed) std::vector<u8>().swap(textures[s.group][s.row].bytes);
    };
    auto run_one = [&](TextureJob& job) {
        run_job(job, ji);
        free_inputs(job);
        if (in.park && job.outcome == Outcome::Encoded)
            for (EmitRow& row : job.rows)
                if (Status s = in.park(row); !s.ok()) {
                    job.park_failed.assign(s.diagnostics().begin(), s.diagnostics().end());
                    break;
                }
        if (in.progress) {
            in.progress->textures_done.fetch_add(1);
            if (job.cached) in.progress->textures_cached.fetch_add(1);
        }
    };
    std::vector<std::size_t> large, rest;
    for (std::size_t i = 0; i < jobs.size(); ++i) (job_texels(jobs[i], textures) >= kSplitTexels ? large : rest).push_back(i);
    const BelowNormalPriority lowered;
    for (const std::size_t i : large) {
        jobs[i].threads = in.workers ? in.workers : background_workers();
        run_one(jobs[i]);
    }
    std::atomic<std::size_t> next{0};
    const unsigned workers = in.workers ? in.workers : default_workers(jobs, rest, textures);
    const foundation::IdNamerSources names = foundation::ScopedIdNamer::current();
    run_on_workers(std::min<unsigned>(workers, static_cast<unsigned>(std::max<std::size_t>(1, rest.size()))), [&](unsigned, unsigned) {
        const foundation::ScopedIdNamer naming(names);
        const BelowNormalPriority lowered_worker;
        for (std::size_t k; (k = next.fetch_add(1)) < rest.size();) run_one(jobs[rest[k]]);
    });
    if (std::ranges::any_of(jobs, [](const TextureJob& j) { return j.outcome == Outcome::Cancelled; }))
        return blocking(kEmitCancelled, "the export was cancelled while its textures were converting", "textures");
    for (const TextureJob& job : jobs)
        if (!job.park_failed.empty()) return Status(job.park_failed);
    for (const TextureJob& job : jobs)
        if (job.unreadable_stock_level)
            return blocking(std::string(kStockLevelUnreadable.code), std::string(kStockLevelUnreadable.message),
                            "RawTexturePackfile " + id_name(*job.unreadable_stock_level, IdKind::Texture));

    const bool full = in.mode == EmitMode::Full;
    auto add = [&](ConversionEntry e) { return report.add(std::move(e)); };
    std::unordered_set<u64> dropped_textures, left_out, unreadable_levels;
    for (const TextureJob& job : jobs) {
        const EmitRow& row = textures[job.group][job.cpu];
        for (const u64 asset : job.left_out_packfiles) {
            left_out.insert(asset);
            if (job.outcome == Outcome::Unreadable) unreadable_levels.insert(asset);
        }
        if (job.outcome == Outcome::Unreadable) {
            dropped_textures.insert(job.name);
            if (Status s = add(texture_entry("QS.TEX.UNREADABLE", row.type, row.name, "", row.name, "", job.reason)); !s.ok()) return s;
            continue;
        }
        if (job.levels_dropped) {
            if (Status s = add(texture_entry("QS.BUDGET.TEXTURE_CAP", row.type, row.name, job.original, job.replacement,
                                             "your per-texture max size of " + std::to_string(job.max_size) + " px dropped " +
                                                 std::to_string(job.levels_dropped) + " level(s); " + job.gate));
                !s.ok())
                return s;
        } else if (Status s = add(texture_entry(job.below_gate ? "QS.TEX.BELOW_GATE" : "QS.F7.ASTC", row.type, row.name, job.original, job.replacement, job.gate)); !s.ok()) {
            return s;
        }
        if (job.capped)
            if (Status s = add(texture_entry("QS.BUDGET.TEXTURE_CAP", row.type, row.name, job.original,
                                             size_text(job.capped->first, job.capped->second),
                                             "the project's Quest texture cap of " + std::to_string(*in.texture_max_dim) + " px"));
                !s.ok())
                return s;
        if (job.budget) {
            BudgetTexture b = *job.budget;
            b.key = AssetKey{row.type, row.name};
            b.name = id_name(job.name, IdKind::Texture);
            b.user_sized = job.max_size != 0;
            budget_out.push_back(std::move(b));
        }
    }

    std::vector<u64> pack_names;
    for (const auto& [asset, at] : packfiles) pack_names.push_back(asset);
    std::ranges::sort(pack_names);
    for (const u64 asset : pack_names) {
        if (claimed.contains(asset) && !left_out.contains(asset)) continue;
        constexpr std::string_view original = "streamed texture level ";
        Status s;
        if (!claimed.contains(asset))
            s = add(texture_entry("QS.TEX.UNREADABLE", packfile_type(), asset, original, asset, "",
                                  "no texture in this export streams it, so it is left out rather than replace a Quest level of the same name"));
        else if (unreadable_levels.contains(asset))
            s = add(texture_entry("QS.TEX.UNREADABLE", packfile_type(), asset, original, asset, "", "its texture could not be converted"));
        else
            s = add(texture_entry("QS.BUDGET.TEXTURE_CAP", packfile_type(), asset, original, asset, "left out",
                                  "its texture's max size or the project's Quest texture cap is below this level"));
        if (!s.ok()) return s;
        left_out.insert(asset);
    }
    for (const auto& [g, r] : stray_gpu) {
        const EmitRow& row = textures[g][r];
        if (Status s = add(texture_entry("QS.TEX.UNREADABLE", row.type, row.name, "texture GPU stream ", row.name, "",
                                         "its texture row is not in the export"));
            !s.ok())
            return s;
    }
    for (const std::string& text : unmatched_overrides)
        if (Status s = add(texture_entry("QS.TEX.OVERRIDE_DROPPED", 0, 0, text, "", "no texture in this level has that name")); !s.ok())
            return s;

    // Streaming lists keep the PC list: it names the textures this export ships, at the scales of the PC meshes it ships.
    for (EmitGroup& group : textures)
        for (EmitRow& row : group) {
            const auto left = [&](u64 texture) { return dropped_textures.contains(texture) || (in.unused != nullptr && in.unused->contains(texture)); };
            if (row.type != streaming_list_type() || (dropped_textures.empty() && in.unused == nullptr)) continue;
            Result<codecs::TextureStreamingResource> list = codecs::decode_texture_streaming(row.bytes);
            if (!list.ok()) continue;
            codecs::TextureStreamingResource& l = list.value();
            std::vector<u32> remap(l.textures.size(), ~0u);
            std::vector<u64> kept, removed;
            for (std::size_t i = 0; i < l.textures.size(); ++i) {
                if (dropped_textures.contains(l.textures[i])) removed.push_back(l.textures[i]);
                if (!left(l.textures[i])) remap[i] = static_cast<u32>(kept.size()), kept.push_back(l.textures[i]);
            }
            if (kept.size() == l.textures.size()) continue;
            for (const u64 t : removed)
                if (Status s = add(texture_entry("QS.TEX.UNREADABLE", row.type, row.name, "", t, "",
                                                 "it is removed from this texture streaming list with the texture"));
                    !s.ok())
                    return s;
            if (!full) continue;
            std::erase_if(l.scales, [&](const codecs::TextureStreamingScale& s) { return s.texture >= remap.size() || remap[s.texture] == ~0u; });
            for (codecs::TextureStreamingScale& s : l.scales) s.texture = remap[s.texture];
            l.textures = std::move(kept);
            row.bytes = codecs::encode_texture_streaming(l);
        }
    if (!full) return {};

    for (EmitGroup& group : textures)
        std::erase_if(group, [&](const EmitRow& row) {
            return (row.type == packfile_type() && (claimed.contains(row.name) || left_out.contains(row.name))) ||
                   (row.type == texture_gpu_type() && std::ranges::any_of(stray_gpu, [&](const auto& at) { return &textures[at.first][at.second] == &row; }));
        });
    for (TextureJob& job : jobs) {
        EmitGroup& group = textures[job.group];
        std::erase_if(group, [&](const EmitRow& row) { return (row.type == texture_type() || row.type == texture_gpu_type()) && row.name == job.name; });
        if (job.outcome != Outcome::Encoded) continue;
        for (EmitRow& row : job.rows) group.push_back(std::move(row));
    }
    return {};
}

Status apply_texture_cap(EmitGroup& group, u32 to_dim) {
    EmitRow* cpu = find_row(group, texture_type());
    if (!cpu) return blocking("QUEST.TEXTURE.CAP", "the group holds no texture row", "texture cap");
    const detail::IdSubject subject{cpu->name, IdKind::Texture};
    if (to_dim == 0) return blocking("QUEST.TEXTURE.CAP", "a cap of 0 px", subject);
    Result<QuestTextureHeader> parsed = parse_quest_texture_header(cpu->bytes);
    if (!parsed.ok()) return Status(std::vector<Diagnostic>(parsed.diagnostics().begin(), parsed.diagnostics().end()));
    const QuestTextureHeader& h = parsed.value();
    const std::optional<QuestBlockShape> shape = block_shape(h.quest_format);
    if (!shape) return blocking("QUEST.TEXTURE.CAP", "Quest format word " + std::to_string(h.quest_format) + " has no block size", subject);
    EmitRow* gpu = find_row(group, texture_gpu_type());
    if (std::max(h.width, h.height) <= to_dim) return {};
    if (h.total_mips == 1 || quest_encode_test_seams().cap_reencodes) return resample_single_level(*cpu, gpu, h, *shape, to_dim);
    if (h.is_volume) return blocking("QUEST.TEXTURE.CAP", "a volume texture's Quest payload does not state its depth", subject);

    u32 n = 0;
    while (n + 1 < h.total_mips && std::max(std::max(1u, h.width >> n), std::max(1u, h.height >> n)) > to_dim) ++n;
    const u32 total = h.total_mips - n, streamed = h.total_mips - h.res_mips;
    const u32 gone_resident = n > streamed ? n - streamed : 0;

    Status out;
    std::unordered_set<u64> dropped_assets;
    for (u32 slot = total; slot < h.total_mips; ++slot)
        if (h.streamed_asset[slot] != -1) {
            dropped_assets.insert(static_cast<u64>(h.streamed_asset[slot]));
            out.add(Diagnostic{Severity::Info, std::string(kCapDroppedLevel), "streamed level left out by the cap",
                               id_name(static_cast<u64>(h.streamed_asset[slot]), IdKind::Texture), std::nullopt, static_cast<u64>(h.streamed_asset[slot]), IdKind::Texture});
        }

    std::vector<u8>& payload_row = h.gpu_stream && gpu ? gpu->bytes : cpu->bytes;
    const std::size_t payload_at = h.gpu_stream ? 0 : kQuestTextureHeaderBytes;
    std::vector<u8> payload;
    std::size_t at = payload_at;
    for (u32 slice = 0; slice < h.slices(); ++slice)
        for (u32 r = 0; r < h.res_mips; ++r) {
            const u32 level = streamed + r;
            const u64 bytes = shape->bytes(std::max(1u, h.width >> level), std::max(1u, h.height >> level));
            if (at + bytes > payload_row.size()) return blocking("QUEST.TEXTURE.CAP", "the payload is shorter than its levels", subject);
            if (r >= gone_resident) payload.insert(payload.end(), payload_row.begin() + std::ptrdiff_t(at), payload_row.begin() + std::ptrdiff_t(at + bytes));
            at += bytes;
        }

    std::vector<u8> header(cpu->bytes.begin(), cpu->bytes.begin() + kQuestTextureHeaderBytes);
    for (u32 slot = total; slot < 16; ++slot) {
        write_i64(header, kIdsAt + 8 * slot, -1);
        write_u32(header, kSizesAt + 4 * slot, 0xFFFFFFFFu);
    }
    const u32 w = std::max(1u, h.width >> n), hh = std::max(1u, h.height >> n);
    write_u32(header, kWidthAt, w);
    write_u32(header, kHeightAt, hh);
    write_u32(header, kTotalAt, total);
    if (gone_resident) {
        write_u32(header, kResWidthAt, w);
        write_u32(header, kResHeightAt, hh);
        write_u32(header, kResMipsAt, h.res_mips - gone_resident);
    }
    write_u32(header, kPayloadAt, static_cast<u32>(payload.size()));
    if (h.gpu_stream && gpu) {
        cpu->bytes = std::move(header);
        gpu->bytes = std::move(payload);
    } else {
        header.insert(header.end(), payload.begin(), payload.end());
        cpu->bytes = std::move(header);
    }
    std::erase_if(group, [&](const EmitRow& row) { return row.type == packfile_type() && dropped_assets.contains(row.name); });
    return out;
}

namespace {

std::string memory_text(u64 bytes) {
    char text[32];
    if (bytes >= 1'000'000) std::snprintf(text, sizeof text, "%.1f MB", double(bytes) / 1e6);
    else std::snprintf(text, sizeof text, "%.0f KB", double(bytes) / 1e3);
    return text;
}

const QuestTextureOverride* probe_override(const QuestTextureOverrides* overrides, u64 name) {
    if (overrides == nullptr) return nullptr;
    for (const auto& [text, row] : *overrides)
        if (parse_texture_name(text) == name && row.footprint) return &row;
    return nullptr;
}

}  // namespace

Result<u64> run_probe_step(EmitRow& cpu, EmitRow& gpu, ConversionReport& report, std::string_view subject, const ProbeStepInputs& in) {
    const auto entry = [&](std::string_view code, std::string replacement, std::string reason) -> Status {
        return report.add(detail::make_entry(code, Family::F8, subject, cpu, detail::family_type_name(cpu.type), std::move(replacement),
                                             std::move(reason), false));
    };
    const auto done = [](Status s, u64 bytes) { return s.ok() ? Result<u64>(bytes) : Result<u64>(std::vector<Diagnostic>(s.diagnostics().begin(), s.diagnostics().end())); };
    const QuestTextureOverride* const user = probe_override(in.encode.overrides, cpu.name);
    const Footprint footprint = user != nullptr ? *user->footprint : kQuestProbeFootprint;
    Result<codecs::ReflectionProbeResource> set = codecs::decode_probe_resource(cpu.bytes);
    const u64 probes = set.ok() ? set.value().gpuoffsets.size() : gpu.bytes.size() / codecs::kProbeCubeBytes;
    const u64 bytes = probes * 6 * quest_probe_face_bytes(footprint);
    const std::string cubes = quest_format_text(footprint, footprint.raw() ? kQuestRawRgba8 : quest_astc_format(footprint, false)) + " cubes";
    std::string reason = probes == 0 ? "the set holds no probes" : user != nullptr ? "your texture override" : "as every stock Quest level has them";

    double clipped_fraction = 0;
    if (in.mode != EmitMode::Plan) {
        Result<ProbeTranscode> t = quest_probe_set(cpu.bytes, gpu.bytes, in.encode, user);
        if (!t.ok()) return Result<u64>(std::vector<Diagnostic>(t.diagnostics().begin(), t.diagnostics().end()));
        cpu.bytes = std::move(t.value().resource);
        gpu.bytes = std::move(t.value().sidecar);
        clipped_fraction = t.value().clipped_fraction;
    }
    if (footprint.raw() && probes != 0) {
        const u64 stock_bytes = probes * 6 * quest_probe_face_bytes(kQuestProbeFootprint);
        return done(entry("QS.F8.PROBE_RAW", cubes, memory_text(bytes) + " instead of " + memory_text(stock_bytes)), bytes);
    }
    if (clipped_fraction == 0) return done(entry("QS.F8.PROBE_TRANSCODED", cubes, std::move(reason)), bytes);
    char clipped[64];
    std::snprintf(clipped, sizeof clipped, "; %.2f%% of texels clipped", clipped_fraction * 100.0);
    return done(entry("QS.F8.PROBE_CLIPPED", cubes, reason + clipped), bytes);
}

}  // namespace echo::quest
