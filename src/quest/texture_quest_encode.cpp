#include <echo/foundation/primitives.hpp>
#include <echo/quest/texture_quest_encode.hpp>

#include <echo/codecs/bc_decode.hpp>
#include <echo/codecs/texture_resource.hpp>
#include <echo/foundation/worker_pool.hpp>
#include <echo/quest/quest_shader_cache.hpp>

#include <astcenc.h>

#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <map>
#include <random>
#include <tuple>

namespace echo::quest {
namespace {

// QUEST_Q4B.md: chosen from footprint -> error measurements on stock PC textures.
constexpr DetailGate kGates[] = {
    {TextureRole::Color, 40.0, 30.0, 0, 0},
    {TextureRole::Normal, 0, 0, 2.0, 6.0},
    {TextureRole::Data, 42.0, 32.0, 0, 0},
    {TextureRole::Hdr, 40.0, 28.0, 0, 0},
};

// Part of every cache key: a new encoder build or a changed encode setup must miss.
constexpr std::string_view kEncoderVersion = "astcenc-5.7.0 sse4.1; q4c-3 probe";
constexpr std::uint32_t kTile = 8;
std::atomic<std::uint64_t> g_encode_calls{0};

Diagnostic refusal(const char* code, std::string message, const std::string& subject) {
    Diagnostic d;
    d.severity = Severity::Blocking;
    d.code = code;
    d.message = std::move(message);
    d.subject = subject;
    return d;
}

template <class T>
Result<T> refused(const char* code, std::string message, const std::string& subject) {
    return Result<T>(std::vector<Diagnostic>{refusal(code, std::move(message), subject)});
}

std::uint64_t hash_bytes(std::uint64_t h, const void* data, std::size_t n) {
    const auto* p = static_cast<const std::uint8_t*>(data);
    std::size_t i = 0;
    for (; i + 8 <= n; i += 8) {
        std::uint64_t w;
        std::memcpy(&w, p + i, 8);
        h = (h ^ w) * 0x9E3779B97F4A7C15ull;
        h ^= h >> 29;
    }
    for (; i < n; ++i) h = (h ^ p[i]) * 0x100000001B3ull;
    return (h ^ n) * 0xBF58476D1CE4E5B9ull;
}

float preset_quality(AstcPreset p) {
    switch (p) {
        case AstcPreset::Fast: return ASTCENC_PRE_FAST;
        case AstcPreset::Thorough: return ASTCENC_PRE_THOROUGH;
        default: return ASTCENC_PRE_MEDIUM;
    }
}

// Quest's ASTC words are all UNORM or sRGB images, so HDR endpoint blocks are never written: an Hdr
// source reaches astcenc only when it lies within [0,1], as linear LDR.
astcenc_profile profile_of(const QuestSourceTexture& src) {
    return src.srgb ? ASTCENC_PRF_LDR_SRGB : ASTCENC_PRF_LDR;
}

constexpr std::uint16_t kHalfOne = 0x3C00;

bool half_in_unit_range(std::uint16_t h) { return h <= kHalfOne || h == 0x8000; }
bool half_negative(std::uint16_t h) { return (h & 0x8000) && (h & 0x7FFF); }

// Round a non-negative half to a smaller unsigned float with the same 5-bit exponent and bias.
std::uint32_t half_to_small_float(std::uint16_t h, int mantissa_bits) {
    const int shift = 10 - mantissa_bits;
    const std::uint32_t inf = 31u << mantissa_bits;
    const std::uint32_t payload = h & 0x3FF;
    if ((h & 0x7C00) == 0x7C00 && payload) return inf | std::max(1u, payload >> shift);
    if (h & 0x8000) return 0;
    if ((h & 0x7C00) == 0x7C00) return inf;
    const std::uint32_t v = h, rounded = (v + (1u << (shift - 1)) - 1 + ((v >> shift) & 1)) >> shift;
    return std::min(rounded, inf - 1);
}

std::uint16_t small_float_to_half(std::uint32_t f, int mantissa_bits) {
    const std::uint32_t exponent = f >> mantissa_bits, mantissa = f & ((1u << mantissa_bits) - 1);
    if (exponent == 31) return static_cast<std::uint16_t>(0x7C00 | mantissa << (10 - mantissa_bits));
    return static_cast<std::uint16_t>(f << (10 - mantissa_bits));
}

template <class F>
bool any_texel_chain(const QuestSourceTexture& src, std::size_t first, F&& bad_level) {
    for (std::size_t i = first; i < src.levels.size(); ++i)
        if (bad_level(src.levels[i])) return true;
    for (const auto& layer : src.layers)
        for (std::size_t i = first; i < layer.size(); ++i)
            if (bad_level(layer[i])) return true;
    return false;
}

bool hdr_in_unit_range(const QuestSourceTexture& src, std::size_t first) {
    return !any_texel_chain(src, first, [](const QuestSourceLevel& lv) {
        return std::ranges::any_of(lv.rgba16f, [](std::uint16_t h) { return !half_in_unit_range(h); });
    });
}

bool hdr_has_alpha(const QuestSourceLevel& lv) {
    for (std::size_t i = 3; i < lv.rgba16f.size(); i += 4)
        if (lv.rgba16f[i] != kHalfOne) return true;
    return false;
}

// Word 47 holds unsigned RGB only; anything signed, negative or with alpha needs RGBA16F.
std::uint32_t hdr_raw_word(const QuestSourceTexture& src, std::size_t first) {
    if (src.pc_dxgi != 95 && src.pc_dxgi != 26) return kQuestRawRgba16F;
    const bool needs_rgba16f = any_texel_chain(src, first, [](const QuestSourceLevel& lv) {
        if (hdr_has_alpha(lv)) return true;
        for (std::size_t t = 0; t < lv.rgba16f.size(); t += 4)
            if (half_negative(lv.rgba16f[t]) || half_negative(lv.rgba16f[t + 1]) || half_negative(lv.rgba16f[t + 2])) return true;
        return false;
    });
    return needs_rgba16f ? kQuestRawRgba16F : kQuestRawR11G11B10F;
}

// astcenc contexts are costly to build, so each thread keeps its own per encode setup.
class ContextPool {
public:
    ~ContextPool() {
        for (auto& [key, ctx] : contexts_) astcenc_context_free(ctx);
    }
    astcenc_context* get(astcenc_profile profile, Footprint fp, AstcPreset preset, unsigned threads, std::string& error) {
        const auto key = std::make_tuple(int(profile), fp.w, fp.h, int(preset), threads);
        if (const auto it = contexts_.find(key); it != contexts_.end()) return it->second;
        astcenc_config cfg{};
        astcenc_error e = astcenc_config_init(profile, fp.w, fp.h, 1, preset_quality(preset), 0, &cfg);
        astcenc_context* ctx = nullptr;
        if (e == ASTCENC_SUCCESS) e = astcenc_context_alloc(&cfg, threads, &ctx, nullptr);
        if (e != ASTCENC_SUCCESS) {
            error = astcenc_get_error_string(e);
            return nullptr;
        }
        return contexts_[key] = ctx;
    }

private:
    std::map<std::tuple<int, std::uint8_t, std::uint8_t, int, unsigned>, astcenc_context*> contexts_;
};

thread_local ContextPool t_contexts;

std::size_t astc_bytes(Footprint fp, std::uint32_t w, std::uint32_t h) {
    return std::size_t((w + fp.w - 1) / fp.w) * ((h + fp.h - 1) / fp.h) * 16;
}

astcenc_image image_of(const QuestSourceTexture& src, std::uint32_t w, std::uint32_t h, void*& slice, const void* px) {
    astcenc_image img{};
    img.dim_x = w;
    img.dim_y = h;
    img.dim_z = 1;
    img.data_type = src.role == TextureRole::Hdr ? ASTCENC_TYPE_F16 : ASTCENC_TYPE_U8;
    slice = const_cast<void*>(px);
    img.data = &slice;
    return img;
}

constexpr astcenc_swizzle kIdentity{ASTCENC_SWZ_R, ASTCENC_SWZ_G, ASTCENC_SWZ_B, ASTCENC_SWZ_A};

Result<QuestSourceLevel> decode_astc(std::span<const std::uint8_t> blocks, Footprint fp, bool srgb, std::uint32_t width,
                                     std::uint32_t height, bool half_float, unsigned threads) {
    const std::string subject = "ASTC " + footprint_name(fp);
    if (fp.raw() || quest_astc_format(fp, srgb) == 0)
        return refused<QuestSourceLevel>("QUEST.TEXTURE.DECODE", "not a footprint any Quest format word names", subject);
    if (width == 0 || height == 0 || width > 16384 || height > 16384 || blocks.size() != astc_bytes(fp, width, height))
        return refused<QuestSourceLevel>("QUEST.TEXTURE.DECODE",
                                         std::to_string(blocks.size()) + " bytes are not a " + std::to_string(width) + "x" +
                                             std::to_string(height) + " image at this footprint",
                                         subject);
    std::string error;
    astcenc_context* ctx = t_contexts.get(srgb ? ASTCENC_PRF_LDR_SRGB : ASTCENC_PRF_LDR, fp, AstcPreset::Fast, threads, error);
    if (!ctx) return refused<QuestSourceLevel>("QUEST.TEXTURE.DECODE", error, subject);
    QuestSourceLevel out{width, height, {}, {}};
    astcenc_image img{};
    img.dim_x = width;
    img.dim_y = height;
    img.dim_z = 1;
    void* slice = nullptr;
    if (half_float) {
        out.rgba16f.resize(std::size_t(width) * height * 4);
        img.data_type = ASTCENC_TYPE_F16;
        slice = out.rgba16f.data();
    } else {
        out.rgba8.resize(std::size_t(width) * height * 4);
        img.data_type = ASTCENC_TYPE_U8;
        slice = out.rgba8.data();
    }
    img.data = &slice;
    std::vector<astcenc_error> errors(threads, ASTCENC_SUCCESS);
    run_on_workers(threads, [&](unsigned worker, unsigned) {
        const BelowNormalPriority lowered;
        errors[worker] = astcenc_decompress_image(ctx, blocks.data(), blocks.size(), &img, &kIdentity, worker);
    });
    astcenc_decompress_reset(ctx);
    for (const astcenc_error e : errors)
        if (e != ASTCENC_SUCCESS) return refused<QuestSourceLevel>("QUEST.TEXTURE.DECODE", astcenc_get_error_string(e), subject);
    return out;
}

constexpr std::uint32_t kProbeTile = 120;   // a multiple of every trial footprint and of the gate's 8x8 tiles
constexpr std::uint32_t kProbeTilesPerSide = 4;

// Up to 4x4 tiles spread evenly over `lv`, stacked into one column. Each starts on a multiple of kProbeTile, so its
// ASTC blocks and gate tiles are exactly the ones the whole level's encode makes there. Empty below one tile.
QuestSourceLevel probe_sample(const QuestSourceLevel& lv, bool hdr) {
    const std::uint32_t cols = lv.width / kProbeTile, rows = lv.height / kProbeTile;
    if (cols == 0 || rows == 0) return {};
    const std::uint32_t nx = std::clamp(cols / 4, 1u, kProbeTilesPerSide), ny = std::clamp(rows / 4, 1u, kProbeTilesPerSide);
    QuestSourceLevel out{kProbeTile, kProbeTile * nx * ny, {}, {}};
    auto gather = [&](auto& to, const auto& from) {
        to.resize(std::size_t(out.width) * out.height * 4);
        auto at = to.begin();
        for (std::uint32_t ty = 0; ty < ny; ++ty)
            for (std::uint32_t tx = 0; tx < nx; ++tx) {
                const std::uint32_t x0 = (2 * tx + 1) * cols / (2 * nx) * kProbeTile, y0 = (2 * ty + 1) * rows / (2 * ny) * kProbeTile;
                for (std::uint32_t y = y0; y < y0 + kProbeTile; ++y)
                    at = std::copy_n(from.begin() + (std::size_t(y) * lv.width + x0) * 4, kProbeTile * 4, at);
            }
    };
    if (hdr) gather(out.rgba16f, lv.rgba16f);
    else gather(out.rgba8, lv.rgba8);
    return out;
}

struct Encoder {
    const QuestSourceTexture& src;
    AstcPreset preset;
    unsigned threads;
    QuestEncodeCache* cache;
    unsigned encodes = 0, cache_hits = 0;

    std::uint64_t key(const QuestSourceLevel& lv, Footprint fp) const {
        std::uint64_t h = hash_bytes(0xCBF29CE484222325ull, kEncoderVersion.data(), kEncoderVersion.size());
        const std::uint32_t setup[] = {lv.width, lv.height, fp.w, fp.h, std::uint32_t(preset), std::uint32_t(src.role),
                                       std::uint32_t(src.srgb)};
        h = hash_bytes(h, setup, sizeof setup);
        return src.role == TextureRole::Hdr ? hash_bytes(h, lv.rgba16f.data(), lv.rgba16f.size() * 2)
                                            : hash_bytes(h, lv.rgba8.data(), lv.rgba8.size());
    }

    Result<std::vector<std::uint8_t>> encode(const QuestSourceLevel& lv, Footprint fp) {
        const std::uint64_t k = cache ? key(lv, fp) : 0;
        if (cache) {
            if (auto hit = cache->find(k); hit && hit->size() == astc_bytes(fp, lv.width, lv.height)) {
                ++cache_hits;
                return std::move(*hit);
            }
        }
        auto blocks = compress(lv, fp);
        if (!blocks.ok()) return blocks;
        ++encodes;
        if (cache) cache->store(k, blocks.value());
        return blocks;
    }

    // One astcenc pass on up to `threads` workers; astcenc hands its blocks out between them.
    Result<std::vector<std::uint8_t>> compress(const QuestSourceLevel& lv, Footprint fp) {
        std::string error;
        astcenc_context* ctx = t_contexts.get(profile_of(src), fp, preset, threads, error);
        if (!ctx) return refused<std::vector<std::uint8_t>>("QUEST.TEXTURE.ENCODE", error, src.name);
        void* slice = nullptr;
        const void* px = src.role == TextureRole::Hdr ? static_cast<const void*>(lv.rgba16f.data()) : lv.rgba8.data();
        astcenc_image img = image_of(src, lv.width, lv.height, slice, px);
        std::vector<std::uint8_t> blocks(astc_bytes(fp, lv.width, lv.height));
        std::vector<astcenc_error> errors(threads, ASTCENC_SUCCESS);
        run_on_workers(threads, [&](unsigned worker, unsigned) {
            const BelowNormalPriority lowered;
            errors[worker] = astcenc_compress_image(ctx, &img, &kIdentity, blocks.data(), blocks.size(), worker);
        });
        astcenc_compress_reset(ctx);
        for (const astcenc_error e : errors)
            if (e != ASTCENC_SUCCESS)
                return refused<std::vector<std::uint8_t>>("QUEST.TEXTURE.ENCODE", astcenc_get_error_string(e), src.name);
        g_encode_calls.fetch_add(1, std::memory_order_relaxed);
        return blocks;
    }

    Result<QuestSourceLevel> decode(std::span<const std::uint8_t> blocks, Footprint fp, std::uint32_t w, std::uint32_t h) {
        return decode_astc(blocks, fp, src.srgb, w, h, src.role == TextureRole::Hdr, threads);
    }
};

std::vector<int> carried_channels(const QuestSourceTexture& src, const QuestSourceLevel& lv) {
    switch (src.pc_dxgi) {
        case 61: case 80: return {0};
        case 83: return {0, 1};
        case 71: case 72: case 95: case 96: return {0, 1, 2};
        default: break;
    }
    bool alpha = false;
    for (std::size_t i = 3; !alpha && i < lv.rgba8.size(); i += 4) alpha = lv.rgba8[i] != 255;
    return alpha ? std::vector<int>{0, 1, 2, 3} : std::vector<int>{0, 1, 2};
}

double psnr(double se, double n, double peak) {
    if (n == 0 || se <= 0) return 99.0;
    return std::min(99.0, 10.0 * std::log10(peak * peak * n / se));
}

double hdr_log(std::uint16_t h) { return std::log2(1.0 + std::max(0.0f, codecs::half_to_float(h))); }

void normal_of(const std::uint8_t* px, double n[3]) {
    const double x = px[0] / 127.5 - 1.0, y = px[1] / 127.5 - 1.0;
    n[0] = x;
    n[1] = y;
    n[2] = std::sqrt(std::max(0.0, 1.0 - x * x - y * y));
    const double len = std::sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
    for (int c = 0; c < 3; ++c) n[c] /= len;
}

GateMeasure judge(const QuestSourceTexture& src, const QuestSourceLevel& ref, const QuestSourceLevel& dec, Footprint fp) {
    const DetailGate& gate = detail_gate(src.role);
    const std::uint32_t w = ref.width, h = ref.height;
    const std::uint32_t tiles_x = (w + kTile - 1) / kTile, tiles_y = (h + kTile - 1) / kTile;
    const std::vector<int> ch = src.role != TextureRole::Hdr ? carried_channels(src, ref)
                                : hdr_has_alpha(ref)        ? std::vector<int>{0, 1, 2, 3}
                                                            : std::vector<int>{0, 1, 2};
    // Per tile: squared error per channel (Normal: summed angle) and texel count.
    std::vector<double> tile_err(std::size_t(tiles_x) * tiles_y * 4, 0.0), tile_n(std::size_t(tiles_x) * tiles_y, 0.0);
    double peak = 255.0;
    if (src.role == TextureRole::Hdr) {
        peak = 1e-6;
        for (const std::uint16_t v : ref.rgba16f) peak = std::max(peak, hdr_log(v));
    }
    for (std::uint32_t y = 0; y < h; ++y)
        for (std::uint32_t x = 0; x < w; ++x) {
            const std::size_t i = (std::size_t(y) * w + x) * 4, t = std::size_t(y / kTile) * tiles_x + x / kTile;
            tile_n[t] += 1;
            if (src.role == TextureRole::Normal) {
                double a[3], b[3];
                normal_of(&ref.rgba8[i], a);
                normal_of(&dec.rgba8[i], b);
                const double dot = std::clamp(a[0] * b[0] + a[1] * b[1] + a[2] * b[2], -1.0, 1.0);
                tile_err[t * 4] += std::acos(dot) * 57.29577951308232;
                continue;
            }
            for (const int c : ch) {
                const double d = src.role == TextureRole::Hdr ? hdr_log(ref.rgba16f[i + c]) - hdr_log(dec.rgba16f[i + c])
                                                              : double(ref.rgba8[i + c]) - double(dec.rgba8[i + c]);
                tile_err[t * 4 + c] += d * d;
            }
        }

    GateMeasure m;
    m.footprint = fp;
    const std::size_t tiles = tile_n.size();
    if (src.role == TextureRole::Normal) {
        double sum = 0, n = 0, worst = 0;
        for (std::size_t t = 0; t < tiles; ++t) {
            sum += tile_err[t * 4];
            n += tile_n[t];
            worst = std::max(worst, tile_err[t * 4] / tile_n[t]);
        }
        m.mean_angle_deg = n ? sum / n : 0;
        m.worst_tile_angle_deg = worst;
        m.psnr_db = m.worst_tile_db = 99.0;
        m.pass = m.mean_angle_deg <= gate.max_mean_angle_deg && m.worst_tile_angle_deg <= gate.max_tile_angle_deg;
        return m;
    }
    // Data judges each channel alone; Color and Hdr pool the carried channels.
    const bool per_channel = src.role == TextureRole::Data;
    const std::vector<std::vector<int>> groups =
        per_channel ? [&] { std::vector<std::vector<int>> g; for (int c : ch) g.push_back({c}); return g; }()
                    : std::vector<std::vector<int>>{ch};
    m.psnr_db = m.worst_tile_db = 99.0;
    for (const auto& group : groups) {
        double se = 0, n = 0, worst = 99.0;
        for (std::size_t t = 0; t < tiles; ++t) {
            double tse = 0;
            for (const int c : group) tse += tile_err[t * 4 + c];
            const double tn = tile_n[t] * group.size();
            se += tse;
            n += tn;
            worst = std::min(worst, psnr(tse, tn, peak));
        }
        m.psnr_db = std::min(m.psnr_db, psnr(se, n, peak));
        m.worst_tile_db = std::min(m.worst_tile_db, worst);
    }
    m.pass = m.psnr_db >= gate.min_psnr_db && m.worst_tile_db >= gate.min_tile_psnr_db;
    return m;
}

Status check_source(const QuestSourceTexture& src) {
    auto bad = [&](std::string why) { return Status(std::vector<Diagnostic>{refusal("QUEST.TEXTURE.SOURCE", std::move(why), src.name)}); };
    if (src.levels.empty()) return bad("no levels");
    for (std::size_t i = 0; i < src.levels.size(); ++i) {
        const QuestSourceLevel& lv = src.levels[i];
        const std::size_t texels = std::size_t(lv.width) * lv.height * 4;
        const std::size_t have = src.role == TextureRole::Hdr ? lv.rgba16f.size() : lv.rgba8.size();
        if (lv.width == 0 || lv.height == 0 || have != texels)
            return bad("level " + std::to_string(i) + " holds " + std::to_string(have) + " values for " +
                       std::to_string(lv.width) + "x" + std::to_string(lv.height));
    }
    for (std::size_t j = 0; j < src.layers.size(); ++j) {
        const auto& layer = src.layers[j];
        if (layer.empty() || layer.size() > src.levels.size()) return bad("layer " + std::to_string(j + 1) + " has no levels or too many");
        for (std::size_t i = 0; i < layer.size(); ++i) {
            const QuestSourceLevel& lv = layer[i];
            const std::size_t have = src.role == TextureRole::Hdr ? lv.rgba16f.size() : lv.rgba8.size();
            if (lv.width != src.levels[i].width || lv.height != src.levels[i].height || have != std::size_t(lv.width) * lv.height * 4)
                return bad("layer " + std::to_string(j + 1) + " level " + std::to_string(i) + " differs from layer 0's size");
        }
    }
    return {};
}

std::vector<std::uint8_t> raw_texels(const QuestSourceLevel& lv, std::uint32_t word) {
    const std::size_t n = std::size_t(lv.width) * lv.height;
    std::vector<std::uint8_t> out;
    if (word == kQuestRawRgba16F) {
        out.resize(n * 8);
        std::memcpy(out.data(), lv.rgba16f.data(), out.size());
        return out;
    }
    if (word == kQuestRawR11G11B10F) {
        out.resize(n * 4);
        for (std::size_t i = 0; i < n; ++i) {
            const std::uint16_t* h = &lv.rgba16f[i * 4];
            const std::uint32_t bits = pack_r11g11b10f(h[0], h[1], h[2]);
            std::memcpy(&out[i * 4], &bits, 4);
        }
        return out;
    }
    if (word == kQuestRawR8) {
        out.resize(n);
        for (std::size_t i = 0; i < n; ++i) out[i] = lv.rgba8[i * 4];
        return out;
    }
    out.resize(n * 4);
    for (std::size_t i = 0; i < n; ++i) {
        out[i * 4 + 0] = lv.rgba8[i * 4 + 2];
        out[i * 4 + 1] = lv.rgba8[i * 4 + 1];
        out[i * 4 + 2] = lv.rgba8[i * 4 + 0];
        out[i * 4 + 3] = lv.rgba8[i * 4 + 3];
    }
    return out;
}

std::string fmt(const char* f, double a, double b) {
    char s[96];
    std::snprintf(s, sizeof s, f, a, b);
    return s;
}

std::string measure_text(TextureRole role, const GateMeasure& m) {
    return role == TextureRole::Normal ? fmt("mean %.2f deg, worst tile %.2f deg", m.mean_angle_deg, m.worst_tile_angle_deg)
                                       : fmt("%.2f dB, worst tile %.2f dB", m.psnr_db, m.worst_tile_db);
}

}  // namespace

std::string_view texture_role_name(TextureRole r) noexcept {
    switch (r) {
        case TextureRole::Color: return "color";
        case TextureRole::Normal: return "normal";
        case TextureRole::Data: return "data";
        case TextureRole::Hdr: return "hdr";
    }
    return "?";
}

TextureRole texture_role_of(std::uint32_t pc_dxgi) noexcept {
    if (pc_dxgi == 83 || pc_dxgi == 84) return TextureRole::Normal;
    if (pc_dxgi == 95 || pc_dxgi == 96 || pc_dxgi == 10 || pc_dxgi == 26) return TextureRole::Hdr;   // BC6H, RGBA16F, R11G11B10F
    return codecs::dxgi_format_is_srgb(pc_dxgi) ? TextureRole::Color : TextureRole::Data;
}

std::span<const DetailGate> quest_detail_gates() noexcept { return kGates; }

const DetailGate& detail_gate(TextureRole role) noexcept { return kGates[static_cast<std::size_t>(role)]; }

std::string footprint_name(Footprint fp) {
    return fp.raw() ? "raw" : std::to_string(fp.w) + "x" + std::to_string(fp.h);
}

std::optional<Footprint> parse_footprint(std::string_view s) {
    if (s == "raw") return kRawFootprint;
    static constexpr Footprint kAll[] = {{4, 4}, {5, 4}, {5, 5}, {6, 5}, {6, 6}, {8, 5}, {8, 6}, {8, 8}};
    for (const Footprint fp : kAll)
        if (s == footprint_name(fp)) return fp;
    return std::nullopt;
}

std::uint32_t pack_r11g11b10f(std::uint16_t r, std::uint16_t g, std::uint16_t b) noexcept {
    return half_to_small_float(r, 6) | half_to_small_float(g, 6) << 11 | half_to_small_float(b, 5) << 22;
}

void unpack_r11g11b10f(std::uint32_t bits, std::uint16_t rgb[3]) noexcept {
    rgb[0] = small_float_to_half(bits & 0x7FF, 6);
    rgb[1] = small_float_to_half(bits >> 11 & 0x7FF, 6);
    rgb[2] = small_float_to_half(bits >> 22, 5);
}

Result<QuestSourceLevel> decode_quest_astc(std::span<const std::uint8_t> blocks, Footprint fp, bool srgb, std::uint32_t width,
                                           std::uint32_t height, bool half_float) {
    return decode_astc(blocks, fp, srgb, width, height, half_float, 1);
}

std::uint32_t quest_astc_format(Footprint fp, bool srgb) noexcept {
    static constexpr Footprint kOrder[] = {{4, 4}, {5, 4}, {5, 5}, {6, 5}, {6, 6}, {8, 5}, {8, 6}, {8, 8}};
    for (std::uint32_t i = 0; i < std::size(kOrder); ++i)
        if (kOrder[i] == fp) return 73 + 2 * i + (srgb ? 1 : 0);
    return 0;
}

Result<QuestTextureOverrides> parse_quest_texture_overrides(std::string_view text) {
    QuestTextureOverrides out;
    std::size_t line_no = 0;
    while (!text.empty()) {
        const std::size_t eol = text.find('\n');
        std::string_view line = text.substr(0, eol);
        text = eol == std::string_view::npos ? std::string_view{} : text.substr(eol + 1);
        ++line_no;
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        if (line.empty() || line.front() == '#') continue;
        std::string_view f[3];
        std::size_t n = 0;
        for (; n < 3 && !line.empty(); ++n) {
            const std::size_t tab = line.find('\t');
            f[n] = line.substr(0, tab);
            line = tab == std::string_view::npos ? std::string_view{} : line.substr(tab + 1);
        }
        QuestTextureOverride ov;
        bool ok = n == 3 && line.empty() && !f[0].empty();
        if (ok && f[1] != "auto") {
            ov.footprint = parse_footprint(f[1]);
            ok = ov.footprint.has_value();
        }
        if (ok) ok = std::from_chars(f[2].data(), f[2].data() + f[2].size(), ov.max_size).ec == std::errc{};
        if (!ok)
            return Result<QuestTextureOverrides>(std::vector<Diagnostic>{refusal(
                "QUEST.TEXTURE.OVERRIDE",
                "line " + std::to_string(line_no) + ": want <texture>\\t<footprint|auto>\\t<max size>", "quest_textures.tsv")});
        out[std::string(f[0])] = ov;
    }
    return out;
}

namespace {

constexpr std::uint32_t kEntryMagic = 0x32585451;   // "QTX2"
constexpr std::size_t kEntryHeaderBytes = 4 + 4 * 8;
constexpr std::uint64_t kFnvBasis = 0xCBF29CE484222325ull;
constexpr std::uint8_t kLevelEntry = 'L', kTextureEntry = 'T';
std::atomic<bool> g_skip_cache_validation{false};

std::uint64_t version_hash() {
    static const std::uint64_t h = hash_bytes(kFnvBasis, kEncoderVersion.data(), kEncoderVersion.size());
    return h;
}

std::uint64_t level_file_key(std::uint64_t key) {
    const std::uint64_t words[] = {kLevelEntry, key};
    return hash_bytes(version_hash(), words, sizeof words);
}

std::uint64_t texture_file_key(const QuestEncodeKey& key) {
    const std::uint64_t words[] = {kTextureEntry, key.hi, key.lo};
    return hash_bytes(version_hash(), words, sizeof words);
}

std::string hex16(std::uint64_t v) {
    char buf[17];
    std::snprintf(buf, sizeof buf, "%016llx", static_cast<unsigned long long>(v));
    return buf;
}

std::optional<std::uint64_t> parse_hex16(std::string_view s) {
    std::uint64_t v = 0;
    if (s.size() != 16) return std::nullopt;
    const auto [end, ec] = std::from_chars(s.data(), s.data() + s.size(), v, 16);
    if (ec != std::errc{} || end != s.data() + s.size()) return std::nullopt;
    return v;
}

void put_bytes(std::vector<std::uint8_t>& out, const void* p, std::size_t n) {
    const auto* b = static_cast<const std::uint8_t*>(p);
    out.insert(out.end(), b, b + n);
}

template <class T>
void put_value(std::vector<std::uint8_t>& out, T v) {
    put_bytes(out, &v, sizeof v);
}

void put_blob(std::vector<std::uint8_t>& out, std::span<const std::uint8_t> b) {
    put_value<std::uint64_t>(out, b.size());
    put_bytes(out, b.data(), b.size());
}

struct EntryReader {
    std::span<const std::uint8_t> in;
    std::size_t at = 0;
    bool ok = true;
    template <class T>
    T get() {
        T v{};
        if (!ok || in.size() - at < sizeof v) {
            ok = false;
            return v;
        }
        std::memcpy(&v, in.data() + at, sizeof v);
        at += sizeof v;
        return v;
    }
    std::vector<std::uint8_t> blob() {
        const std::uint64_t n = get<std::uint64_t>();
        if (!ok || in.size() - at < n) {
            ok = false;
            return {};
        }
        std::vector<std::uint8_t> b(in.begin() + std::ptrdiff_t(at), in.begin() + std::ptrdiff_t(at + n));
        at += n;
        return b;
    }
};

void put_measure(std::vector<std::uint8_t>& out, const GateMeasure& m) {
    put_value(out, m.footprint.w);
    put_value(out, m.footprint.h);
    for (const double v : {m.psnr_db, m.worst_tile_db, m.mean_angle_deg, m.worst_tile_angle_deg}) put_value(out, v);
    put_value<std::uint8_t>(out, m.pass);
}

GateMeasure get_measure(EntryReader& r) {
    GateMeasure m;
    m.footprint.w = r.get<std::uint8_t>();
    m.footprint.h = r.get<std::uint8_t>();
    m.psnr_db = r.get<double>();
    m.worst_tile_db = r.get<double>();
    m.mean_angle_deg = r.get<double>();
    m.worst_tile_angle_deg = r.get<double>();
    m.pass = r.get<std::uint8_t>() != 0;
    return m;
}

void put_chain(std::vector<std::uint8_t>& out, const std::vector<std::vector<std::uint8_t>>& chain) {
    put_value<std::uint64_t>(out, chain.size());
    for (const auto& level : chain) put_blob(out, level);
}

std::vector<std::vector<std::uint8_t>> get_chain(EntryReader& r) {
    const std::uint64_t n = r.get<std::uint64_t>();
    std::vector<std::vector<std::uint8_t>> chain;
    for (std::uint64_t i = 0; r.ok && i < n; ++i) chain.push_back(r.blob());
    return chain;
}

std::vector<std::uint8_t> serialize(const QuestEncodedTexture& t) {
    std::vector<std::uint8_t> out;
    put_value(out, t.footprint.w);
    put_value(out, t.footprint.h);
    for (const std::uint32_t v : {t.quest_format, t.bytes_per_block, t.width, t.height, t.levels_dropped}) put_value(out, v);
    put_value<std::uint8_t>(out, t.kept_raw);
    put_value<std::uint8_t>(out, t.overridden);
    put_measure(out, t.measure);
    put_value<std::uint64_t>(out, t.trials.size());
    for (const GateMeasure& m : t.trials) put_measure(out, m);
    put_chain(out, t.levels);
    put_value<std::uint64_t>(out, t.layer_levels.size());
    for (const auto& chain : t.layer_levels) put_chain(out, chain);
    put_blob(out, std::span(reinterpret_cast<const std::uint8_t*>(t.note.data()), t.note.size()));
    return out;
}

std::optional<QuestEncodedTexture> deserialize(std::span<const std::uint8_t> payload) {
    EntryReader r{payload};
    QuestEncodedTexture t;
    t.footprint.w = r.get<std::uint8_t>();
    t.footprint.h = r.get<std::uint8_t>();
    t.quest_format = r.get<std::uint32_t>();
    t.bytes_per_block = r.get<std::uint32_t>();
    t.width = r.get<std::uint32_t>();
    t.height = r.get<std::uint32_t>();
    t.levels_dropped = r.get<std::uint32_t>();
    t.kept_raw = r.get<std::uint8_t>() != 0;
    t.overridden = r.get<std::uint8_t>() != 0;
    t.measure = get_measure(r);
    const std::uint64_t trials = r.get<std::uint64_t>();
    for (std::uint64_t i = 0; r.ok && i < trials; ++i) t.trials.push_back(get_measure(r));
    t.levels = get_chain(r);
    const std::uint64_t layers = r.get<std::uint64_t>();
    for (std::uint64_t i = 0; r.ok && i < layers; ++i) t.layer_levels.push_back(get_chain(r));
    const std::vector<std::uint8_t> note = r.blob();
    if (!r.ok || r.at != payload.size()) return std::nullopt;
    t.note.assign(note.begin(), note.end());
    t.cache_hits = 1;
    return t;
}

// A cache file: magic, file key, version hash, payload size, payload checksum, then the payload.
std::vector<std::uint8_t> wrap_entry(std::uint64_t file_key, const std::vector<std::uint8_t>& payload) {
    std::vector<std::uint8_t> out;
    out.reserve(kEntryHeaderBytes + payload.size());
    put_value(out, kEntryMagic);
    for (const std::uint64_t v : {file_key, version_hash(), std::uint64_t(payload.size()), hash_bytes(kFnvBasis, payload.data(), payload.size())})
        put_value(out, v);
    put_bytes(out, payload.data(), payload.size());
    return out;
}

std::optional<std::vector<std::uint8_t>> unwrap_entry(std::vector<std::uint8_t>&& file, std::uint64_t file_key) {
    EntryReader r{file};
    const std::uint32_t magic = r.get<std::uint32_t>();
    const std::uint64_t key = r.get<std::uint64_t>(), version = r.get<std::uint64_t>(), size = r.get<std::uint64_t>(),
                        checksum = r.get<std::uint64_t>();
    if (!r.ok || magic != kEntryMagic || key != file_key || version != version_hash() || size != file.size() - kEntryHeaderBytes)
        return std::nullopt;
    if (!g_skip_cache_validation && hash_bytes(kFnvBasis, file.data() + kEntryHeaderBytes, size) != checksum) return std::nullopt;
    file.erase(file.begin(), file.begin() + kEntryHeaderBytes);
    return std::move(file);
}

std::optional<std::vector<std::uint8_t>> read_whole(const std::filesystem::path& path) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return std::nullopt;
    std::vector<std::uint8_t> bytes((std::istreambuf_iterator<char>(f)), {});
    if (f.bad()) return std::nullopt;
    return bytes;
}

// Unique across threads by the counter and across processes by the random seed.
std::uint64_t temp_token() {
    static const std::uint64_t seed = std::uint64_t(std::random_device{}()) << 32 ^ std::random_device{}();
    static std::atomic<std::uint64_t> counter{0};
    return seed ^ counter.fetch_add(1) * 0x9E3779B97F4A7C15ull;
}

}  // namespace

QuestEncodeCache::QuestEncodeCache(std::filesystem::path dir, std::uint64_t max_bytes) : dir_(std::move(dir)), max_bytes_(max_bytes) {
    namespace fs = std::filesystem;
    if (dir_.empty()) return;
    std::error_code ec;
    fs::create_directories(dir_, ec);
    struct Found {
        fs::file_time_type time;
        std::uint64_t file_key, bytes;
    };
    std::vector<Found> found;
    const fs::file_time_type now = fs::file_time_type::clock::now();
    for (fs::directory_iterator it(dir_, ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code fe;
        const fs::path& p = it->path();
        const std::string ext = echo::path_utf8(p.extension());
        const fs::file_time_type time = it->last_write_time(fe);
        if (ext == ".astc" || (ext == ".tmp" && !fe && now - time > std::chrono::hours(1))) {   // the Q4b format; a crashed write
            fs::remove(p, fe);
            continue;
        }
        const std::uint64_t bytes = it->file_size(fe);
        if (ext != ".qtx" || fe) continue;
        if (const std::optional<std::uint64_t> key = parse_hex16(echo::path_utf8(p.stem()))) found.push_back({time, *key, bytes});
    }
    std::ranges::sort(found, [](const Found& a, const Found& b) { return a.time != b.time ? a.time < b.time : a.file_key < b.file_key; });
    std::lock_guard lock(mutex_);
    for (const Found& f : found) index_locked(f.file_key, f.bytes);
    evict_locked(std::nullopt);
}

std::filesystem::path QuestEncodeCache::entry_path(std::uint64_t file_key) const { return dir_ / (hex16(file_key) + ".qtx"); }

void QuestEncodeCache::index_locked(std::uint64_t file_key, std::uint64_t bytes) {
    DiskEntry& e = disk_[file_key];
    disk_bytes_ = disk_bytes_ - e.bytes + bytes;
    e.bytes = bytes;
    e.used = ++tick_;
}

void QuestEncodeCache::drop_locked(std::uint64_t file_key) {
    std::error_code ec;
    std::filesystem::remove(entry_path(file_key), ec);
    if (const auto it = disk_.find(file_key); it != disk_.end()) {
        disk_bytes_ -= it->second.bytes;
        disk_.erase(it);
    }
}

void QuestEncodeCache::evict_locked(std::optional<std::uint64_t> keep) {
    if (disk_bytes_ <= max_bytes_) return;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> by_use;   // last use, file key
    by_use.reserve(disk_.size());
    for (const auto& [k, e] : disk_)
        if (k != keep) by_use.emplace_back(e.used, k);
    std::ranges::sort(by_use);
    const std::uint64_t target = max_bytes_ / 10 * 9;   // a tenth of headroom, so a full cache does not evict on every store
    for (const auto& [used, k] : by_use) {
        if (disk_bytes_ <= target) break;
        drop_locked(k);
    }
}

std::optional<std::vector<std::uint8_t>> QuestEncodeCache::find_payload(std::uint64_t file_key) {
    if (dir_.empty()) {
        std::lock_guard lock(mutex_);
        if (const auto it = memory_.find(file_key); it != memory_.end()) {
            ++hits_;
            return it->second;
        }
        ++misses_;
        return std::nullopt;
    }
    const std::filesystem::path path = entry_path(file_key);
    std::optional<std::vector<std::uint8_t>> bytes = read_whole(path);   // outside the lock: workers read in parallel
    const std::uint64_t file_bytes = bytes ? bytes->size() : 0;
    std::optional<std::vector<std::uint8_t>> payload = bytes ? unwrap_entry(std::move(*bytes), file_key) : std::nullopt;
    std::lock_guard lock(mutex_);
    if (!payload) {
        ++misses_;
        if (file_bytes) drop_locked(file_key);
        return std::nullopt;
    }
    ++hits_;
    index_locked(file_key, file_bytes);
    std::error_code ec;
    std::filesystem::last_write_time(path, std::filesystem::file_time_type::clock::now(), ec);   // the next process's LRU order
    return payload;
}

void QuestEncodeCache::store_payload(std::uint64_t file_key, const std::vector<std::uint8_t>& payload) {
    if (dir_.empty()) {
        std::lock_guard lock(mutex_);
        memory_[file_key] = payload;
        return;
    }
    const std::vector<std::uint8_t> bytes = wrap_entry(file_key, payload);
    if (bytes.size() > max_bytes_) return;
    const std::filesystem::path temp = dir_ / (hex16(file_key) + "." + hex16(temp_token()) + ".tmp");
    bool written = false;
    {
        std::ofstream out(temp, std::ios::binary | std::ios::trunc);
        out.write(reinterpret_cast<const char*>(bytes.data()), std::streamsize(bytes.size()));
        out.close();
        written = !out.fail();
    }
    std::error_code ec;
    if (written) std::filesystem::rename(temp, entry_path(file_key), ec);
    if (!written || ec) {
        std::filesystem::remove(temp, ec);
        return;
    }
    std::lock_guard lock(mutex_);
    index_locked(file_key, bytes.size());
    evict_locked(file_key);
}

std::optional<std::vector<std::uint8_t>> QuestEncodeCache::find(std::uint64_t key) { return find_payload(level_file_key(key)); }

void QuestEncodeCache::store(std::uint64_t key, const std::vector<std::uint8_t>& blocks) { store_payload(level_file_key(key), blocks); }

std::optional<QuestEncodedTexture> QuestEncodeCache::find_texture(const QuestEncodeKey& key) {
    const std::uint64_t fk = texture_file_key(key);
    std::optional<std::vector<std::uint8_t>> payload = find_payload(fk);
    if (!payload) return std::nullopt;
    std::optional<QuestEncodedTexture> t = deserialize(*payload);
    if (!t) {
        std::lock_guard lock(mutex_);
        --hits_;
        ++misses_;
        if (dir_.empty()) memory_.erase(fk);
        else drop_locked(fk);
    }
    return t;
}

void QuestEncodeCache::store_texture(const QuestEncodeKey& key, const QuestEncodedTexture& t) {
    store_payload(texture_file_key(key), serialize(t));
}

std::size_t QuestEncodeCache::hits() const {
    std::lock_guard lock(mutex_);
    return hits_;
}

std::size_t QuestEncodeCache::misses() const {
    std::lock_guard lock(mutex_);
    return misses_;
}

std::uint64_t QuestEncodeCache::disk_bytes() const {
    std::lock_guard lock(mutex_);
    return disk_bytes_;
}

void QuestEncodeCache::skip_validation_for_tests(bool on) noexcept { g_skip_cache_validation = on; }

QuestEncodeKey quest_encode_key(std::span<const std::span<const std::uint8_t>> source, const QuestEncodeOptions& options,
                                const QuestTextureOverride* override_row) {
    std::vector<std::uint8_t> setup(kEncoderVersion.begin(), kEncoderVersion.end());
    put_value<std::uint8_t>(setup, static_cast<std::uint8_t>(options.preset));
    if (override_row && !quest_encode_test_seams().key_ignores_override) {
        put_value<std::uint8_t>(setup, override_row->footprint.has_value());
        put_value<std::uint8_t>(setup, override_row->footprint ? override_row->footprint->w : 0);
        put_value<std::uint8_t>(setup, override_row->footprint ? override_row->footprint->h : 0);
        put_value(setup, override_row->max_size);
    } else {
        put_value<std::uint8_t>(setup, 0xFF);   // no override row
    }
    for (const Footprint fp : options.trials) {
        put_value(setup, fp.w);
        put_value(setup, fp.h);
    }
    std::vector<std::span<const std::uint8_t>> parts;
    std::vector<std::uint64_t> sizes;   // each part's length, so moving bytes between parts changes the key
    sizes.reserve(source.size());
    for (const auto& part : source) sizes.push_back(part.size());
    parts.emplace_back(setup);
    parts.emplace_back(reinterpret_cast<const std::uint8_t*>(sizes.data()), sizes.size() * sizeof(std::uint64_t));
    parts.insert(parts.end(), source.begin(), source.end());
    const std::array<std::uint8_t, 32> digest = sha256_parts(parts);
    QuestEncodeKey key;
    std::memcpy(&key.hi, digest.data(), 8);
    std::memcpy(&key.lo, digest.data() + 8, 8);
    return key;
}

std::uint64_t quest_encode_calls() noexcept { return g_encode_calls.load(); }

QuestEncodeTestSeams& quest_encode_test_seams() noexcept {
    static QuestEncodeTestSeams seams;
    return seams;
}

std::vector<std::uint8_t> quest_raw_texels(const QuestSourceLevel& lv, std::uint32_t word) { return raw_texels(lv, word); }

Result<std::vector<std::uint8_t>> encode_quest_level(const QuestSourceTexture& like, const QuestSourceLevel& lv, Footprint fp,
                                                     AstcPreset preset) {
    QuestSourceTexture one{like.name, like.pc_dxgi, like.srgb, like.role, {lv}, {}};
    if (Status s = check_source(one); !s.ok()) return Result<std::vector<std::uint8_t>>(std::vector<Diagnostic>(s.diagnostics().begin(), s.diagnostics().end()));
    if (fp.raw()) return refused<std::vector<std::uint8_t>>("QUEST.TEXTURE.ENCODE", "a raw footprint is not an ASTC encode", like.name);
    Encoder enc{one, preset, 1, nullptr};
    return enc.encode(one.levels.front(), fp);
}

Result<GateMeasure> measure_footprint(const QuestSourceTexture& src, Footprint fp, AstcPreset preset) {
    if (Status s = check_source(src); !s.ok()) return Result<GateMeasure>(std::vector<Diagnostic>(s.diagnostics().begin(), s.diagnostics().end()));
    Encoder enc{src, preset, 1, nullptr};
    const QuestSourceLevel& lv = src.levels.front();
    auto blocks = enc.encode(lv, fp);
    if (!blocks.ok()) return Result<GateMeasure>(std::vector<Diagnostic>(blocks.diagnostics().begin(), blocks.diagnostics().end()));
    auto dec = enc.decode(blocks.value(), fp, lv.width, lv.height);
    if (!dec.ok()) return Result<GateMeasure>(std::vector<Diagnostic>(dec.diagnostics().begin(), dec.diagnostics().end()));
    return judge(src, lv, dec.value(), fp);
}

Result<QuestEncodedTexture> encode_for_quest(const QuestSourceTexture& src, const QuestEncodeOptions& options) {
    using R = Result<QuestEncodedTexture>;
    auto pass_on = [](const auto& r) { return R(std::vector<Diagnostic>(r.diagnostics().begin(), r.diagnostics().end())); };
    if (Status s = check_source(src); !s.ok()) return pass_on(s);
    auto cancelled = [&] { return options.cancel && options.cancel->load(std::memory_order_relaxed); };

    QuestEncodedTexture out;
    std::size_t first = 0;
    const QuestTextureOverride* ov = nullptr;
    if (options.overrides)
        if (const auto it = options.overrides->find(src.name); it != options.overrides->end()) ov = &it->second;
    if (ov && ov->max_size) {
        while (first + 1 < src.levels.size() &&
               (src.levels[first].width > ov->max_size || src.levels[first].height > ov->max_size))
            ++first;
        if (first) {
            out.overridden = true;
            out.note = "override max size " + std::to_string(ov->max_size) + ": " + std::to_string(first) + " level(s) dropped";
        }
    }
    out.levels_dropped = static_cast<std::uint32_t>(first);
    const QuestSourceLevel& top = src.levels[first];
    out.width = top.width;
    out.height = top.height;

    const bool full_ladder = quest_encode_test_seams().full_ladder;
    Encoder enc{src, full_ladder ? AstcPreset::Medium : options.preset, full_ladder ? 1u : std::max(1u, options.threads), options.cache};
    std::vector<std::uint8_t> top_blocks;
    std::vector<std::vector<std::uint8_t>> layer_tops(src.layers.size());
    auto try_footprint = [&](Footprint fp) -> Status {
        auto judged = [&](const QuestSourceLevel& lv, std::vector<std::uint8_t>& blocks_out) -> Result<GateMeasure> {
            auto blocks = enc.encode(lv, fp);
            if (!blocks.ok()) return Result<GateMeasure>(std::vector<Diagnostic>(blocks.diagnostics().begin(), blocks.diagnostics().end()));
            auto dec = enc.decode(blocks.value(), fp, lv.width, lv.height);
            if (!dec.ok()) return Result<GateMeasure>(std::vector<Diagnostic>(dec.diagnostics().begin(), dec.diagnostics().end()));
            blocks_out = std::move(blocks.value());
            return judge(src, lv, dec.value(), fp);
        };
        auto m = judged(top, top_blocks);
        if (!m.ok()) return Status(std::vector<Diagnostic>(m.diagnostics().begin(), m.diagnostics().end()));
        GateMeasure all = m.value();
        for (std::size_t j = 0; j < src.layers.size(); ++j) {
            if (src.layers[j].size() <= first) continue;
            auto lm = judged(src.layers[j][first], layer_tops[j]);
            if (!lm.ok()) return Status(std::vector<Diagnostic>(lm.diagnostics().begin(), lm.diagnostics().end()));
            const GateMeasure& l = lm.value();
            all.psnr_db = std::min(all.psnr_db, l.psnr_db);
            all.worst_tile_db = std::min(all.worst_tile_db, l.worst_tile_db);
            all.mean_angle_deg = std::max(all.mean_angle_deg, l.mean_angle_deg);
            all.worst_tile_angle_deg = std::max(all.worst_tile_angle_deg, l.worst_tile_angle_deg);
            all.pass = all.pass && l.pass;
        }
        out.trials.push_back(all);
        if (cancelled()) return Status(std::vector<Diagnostic>{refusal(kQuestEncodeCancelled.data(), "the export was cancelled", src.name)});
        return {};
    };

    const bool hdr = src.role == TextureRole::Hdr;
    const bool astc_can_hold = !hdr || hdr_in_unit_range(src, first);
    const std::span<const Footprint> trials = options.trials;
    // The sparsest footprint whose encode of the probe sample passes the gate. When none does, or the level is too
    // small to sample, the densest: that is where the whole level is likeliest to pass.
    bool probe_passed_nowhere = false;
    auto probe_start = [&](std::size_t& start) -> Status {
        start = trials.size() - 1;
        const QuestSourceLevel sample = probe_sample(top, hdr);
        if (sample.width == 0) return {};
        for (std::size_t i = 0; i < trials.size(); ++i) {
            auto blocks = enc.compress(sample, trials[i]);
            if (!blocks.ok()) return Status(std::vector<Diagnostic>(blocks.diagnostics().begin(), blocks.diagnostics().end()));
            auto dec = enc.decode(blocks.value(), trials[i], sample.width, sample.height);
            if (!dec.ok()) return Status(std::vector<Diagnostic>(dec.diagnostics().begin(), dec.diagnostics().end()));
            out.probes.push_back(judge(src, sample, dec.value(), trials[i]));
            if (out.probes.back().pass) {
                start = i;
                return {};
            }
        }
        probe_passed_nowhere = true;
        return {};
    };
    std::optional<Footprint> chosen;
    if (ov && ov->footprint) {
        out.overridden = true;
        out.note += std::string(out.note.empty() ? "" : "; ") + "override footprint " + footprint_name(*ov->footprint);
        if (!ov->footprint->raw()) {
            if (Status s = try_footprint(*ov->footprint); !s.ok()) return pass_on(s);
            chosen = ov->footprint;
            if (!astc_can_hold) out.note += ": values outside [0,1] clamped";
        }
    } else if (astc_can_hold && !trials.empty()) {
        std::size_t at = 0;
        if (!full_ladder)
            if (Status s = probe_start(at); !s.ok()) return pass_on(s);
        const std::size_t end = full_ladder ? trials.size() : at + 1;
        for (; at < end; ++at) {
            if (Status s = try_footprint(trials[at]); !s.ok()) return pass_on(s);
            if (out.trials.back().pass) {
                chosen = trials[at];
                break;
            }
        }
        // The one retry is the best ASTC can do: the densest footprint under a deeper search. A retry one footprint
        // denser at the same preset left real normal maps raw that this keeps at 4x4. A texture whose probe passed
        // nowhere is not retried: on mpl_arena_a that retry rescued 2 of 29 and cost up to 2.9 s each.
        const AstcPreset deeper = std::max(enc.preset, AstcPreset::Medium);
        if (!chosen && !full_ladder && !probe_passed_nowhere && (trials[end - 1] != trials.back() || deeper != enc.preset)) {
            enc.preset = deeper;
            if (Status s = try_footprint(trials.back()); !s.ok()) return pass_on(s);
            if (out.trials.back().pass) chosen = trials.back();
        }
    }

    out.layer_levels.resize(src.layers.size());
    if (chosen) {
        out.footprint = *chosen;
        out.quest_format = quest_astc_format(*chosen, src.srgb);
        out.measure = out.trials.back();
        out.levels.push_back(std::move(top_blocks));
        for (std::size_t i = first + 1; i < src.levels.size(); ++i) {
            auto blocks = enc.encode(src.levels[i], *chosen);
            if (!blocks.ok()) return pass_on(blocks);
            out.levels.push_back(std::move(blocks.value()));
        }
        for (std::size_t j = 0; j < src.layers.size(); ++j) {
            if (src.layers[j].size() <= first) continue;
            out.layer_levels[j].push_back(std::move(layer_tops[j]));
            for (std::size_t i = first + 1; i < src.layers[j].size(); ++i) {
                auto blocks = enc.encode(src.layers[j][i], *chosen);
                if (!blocks.ok()) return pass_on(blocks);
                out.layer_levels[j].push_back(std::move(blocks.value()));
            }
        }
    } else {
        out.footprint = kRawFootprint;
        out.kept_raw = true;
        out.quest_format = hdr                  ? hdr_raw_word(src, first)
                           : src.pc_dxgi == 61  ? kQuestRawR8
                           : src.srgb           ? kQuestRawRgba8Srgb
                                                : kQuestRawRgba8;
        out.bytes_per_block = out.quest_format == kQuestRawR8 ? 1 : out.quest_format == kQuestRawRgba16F ? 8 : 4;
        out.measure = {kRawFootprint, 99.0, 99.0, 0, 0, true};
        if (!out.overridden)
            out.note = !astc_can_hold    ? "kept raw: values outside [0,1], which Quest's UNORM ASTC cannot hold"
                       : out.trials.empty() ? "kept raw: no trial footprints"
                                            : "kept raw: no footprint tried passes the " + std::string(texture_role_name(src.role)) +
                                                  " gate (" + footprint_name(out.trials.back().footprint) + ": " +
                                                  measure_text(src.role, out.trials.back()) + ")";
        if (out.quest_format == kQuestRawR11G11B10F && src.pc_dxgi == 95) out.note += "; half floats rounded to R11G11B10F";
        if (out.quest_format == kQuestRawRgba16F) out.note += "; word 32 (RGBA16F) has no stock Quest witness";
        for (std::size_t i = first; i < src.levels.size(); ++i)
            out.levels.push_back(raw_texels(src.levels[i], out.quest_format));
        for (std::size_t j = 0; j < src.layers.size(); ++j)
            for (std::size_t i = first; i < src.layers[j].size(); ++i)
                out.layer_levels[j].push_back(raw_texels(src.layers[j][i], out.quest_format));
    }
    out.encodes = enc.encodes;
    out.cache_hits = enc.cache_hits;
    return out;
}

std::vector<Result<QuestEncodedTexture>> encode_textures_for_quest(std::span<const QuestSourceTexture> textures,
                                                                   const QuestEncodeOptions& options, unsigned workers) {
    std::vector<std::optional<Result<QuestEncodedTexture>>> slots(textures.size());
    QuestEncodeOptions one = options;
    one.threads = 1;
    if (workers == 0) workers = background_workers();
    workers = std::min<unsigned>(workers, static_cast<unsigned>(textures.size()));
    std::atomic<std::size_t> next{0};
    run_on_workers(workers, [&](unsigned, unsigned) {
        const BelowNormalPriority lowered;
        for (std::size_t i; (i = next++) < textures.size();) slots[i].emplace(encode_for_quest(textures[i], one));
    });
    std::vector<Result<QuestEncodedTexture>> out;
    out.reserve(slots.size());
    for (auto& s : slots) out.push_back(std::move(*s));
    return out;
}

std::string quest_texture_report_header() {
    return "texture\tpc_dxgi\trole\tsize\tlevels\tfootprint\tquest_format\terror\tstatus\tnote\n";
}

std::string quest_texture_report_row(const QuestSourceTexture& src, const QuestEncodedTexture& enc) {
    const char* status = enc.overridden ? "override" : enc.kept_raw ? "kept raw" : "encoded";
    return src.name + "\t" + std::to_string(src.pc_dxgi) + "\t" + std::string(texture_role_name(src.role)) + "\t" +
           std::to_string(enc.width) + "x" + std::to_string(enc.height) + "\t" + std::to_string(enc.levels.size()) + "\t" +
           footprint_name(enc.footprint) + "\t" + std::to_string(enc.quest_format) + "\t" +
           (enc.kept_raw ? std::string("exact") : measure_text(src.role, enc.measure)) + "\t" + status + "\t" + enc.note + "\n";
}

}  // namespace echo::quest
