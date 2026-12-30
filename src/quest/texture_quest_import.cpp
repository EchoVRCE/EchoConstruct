#include <echo/foundation/primitives.hpp>
#include <echo/quest/texture_quest_import.hpp>

#include <echo/codecs/bc_decode.hpp>
#include <echo/codecs/bc_encoder.hpp>
#include <echo/codecs/texture_author.hpp>
#include <echo/codecs/texture_resource.hpp>
#include <echo/foundation/data_overlay.hpp>
#include <echo/foundation/worker_pool.hpp>
#include <echo/quest/keys.hpp>
#include <echo/quest/quest_source.hpp>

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
#include <set>
#include <thread>

namespace echo::quest {
namespace {

namespace fs = std::filesystem;

// Part of every cache key: a changed converter must miss.
// Bump with any change to the bytes the codecs BC encoders produce, CPU or the registered GPU encoder.
constexpr std::string_view kBcEncoderVersion = "bc-2";
constexpr std::string_view kConverterVersion = "qi1-2; texperf: preferred (GPU) or fast CPU bc7 fast, then CPU normal; bc5; bc4; bc6h mode 11 or GPU";
constexpr std::size_t kHeaderBytes = 248;
constexpr u32 kTile = 8;

constexpr u32 kDxgiRgba16F = 10, kDxgiR11G11B10F = 26, kDxgiR8 = 61, kDxgiBc4 = 80, kDxgiBc5 = 83;
constexpr u32 kDxgiBgra8 = 87, kDxgiBgra8Srgb = 91, kDxgiBc6h = 95, kDxgiBc7 = 98, kDxgiBc7Srgb = 99;

// QUEST_IMPORT_DESIGN 6.1, fixed before any measurement.
constexpr double kColorPsnr = 40.0, kColorTileP5 = 34.0;
constexpr double kNormalMeanAngle = 1.5, kNormalTileAngle = 4.0;
constexpr double kSinglePsnr = 40.0, kHdrLogPsnr = 35.0;
constexpr double kPerfectTileDb = 99.0;

Diagnostic refusal(const char* code, std::string message, std::string subject) {
    Diagnostic d;
    d.severity = Severity::Blocking;
    d.code = code;
    d.message = std::move(message);
    d.subject = std::move(subject);
    return d;
}

template <class T>
Result<T> refused(const char* code, std::string message, std::string subject = "CGTextureResourceAndroid") {
    return Result<T>(std::vector<Diagnostic>{refusal(code, std::move(message), std::move(subject))});
}

std::string first_message(std::span<const Diagnostic> diags) {
    return diags.empty() ? std::string("refused") : diags.front().code + ": " + diags.front().message;
}

u32 read_u32(std::span<const u8> b, std::size_t at) {
    u32 v;
    std::memcpy(&v, b.data() + at, 4);
    return v;
}

u32 level_dim(u32 full, u32 level) { return std::max(1u, full >> level); }

std::string hex16(u64 v) {
    char buf[19];
    std::snprintf(buf, sizeof buf, "0x%016llX", static_cast<unsigned long long>(v));
    return buf;
}

// Word-wise FNV-1a: the cache hashes whole texture chains, so it reads 8 bytes a step.
u64 hash_bytes(u64 h, std::span<const u8> bytes) {
    constexpr u64 kPrime = 0x100000001B3ull;
    std::size_t i = 0;
    for (; i + 8 <= bytes.size(); i += 8) {
        u64 w;
        std::memcpy(&w, bytes.data() + i, 8);
        h = (h ^ w) * kPrime;
    }
    for (; i < bytes.size(); ++i) h = (h ^ bytes[i]) * kPrime;
    return h;
}

std::optional<u32> raw_bytes_per_texel(u32 word) {
    switch (word) {
        case kQuestRawR8: return 1;
        case kQuestRawRgba8:
        case kQuestRawRgba8Srgb:
        case kQuestRawR11G11B10F: return 4;
        case kQuestRawRgba16F: return 8;
        default: return std::nullopt;
    }
}

std::optional<u64> image_bytes(u32 word, u32 w, u32 h) {
    if (const auto fp = quest_word_footprint(word)) return u64((w + fp->w - 1) / fp->w) * ((h + fp->h - 1) / fp->h) * 16;
    if (const auto bpt = raw_bytes_per_texel(word)) return u64(w) * h * *bpt;
    return std::nullopt;
}

double psnr(double se, double n, double peak) {
    if (n <= 0) return kPerfectTileDb;
    const double mse = se / n;
    return mse <= 0 ? kPerfectTileDb : std::min(kPerfectTileDb, 10.0 * std::log10(peak * peak / mse));
}

double percentile5(std::vector<double>& v) {
    if (v.empty()) return kPerfectTileDb;
    std::sort(v.begin(), v.end());
    return v[std::size_t(0.05 * double(v.size() - 1))];
}

// BC blocks need whole 4x4 tiles: the edge texels are repeated into the padding, which the GPU never samples.
template <class T>
std::vector<T> padded(const std::vector<T>& px, u32 w, u32 h, u32 channels, u32& pw, u32& ph) {
    pw = (w + 3) & ~3u;
    ph = (h + 3) & ~3u;
    std::vector<T> out(std::size_t(pw) * ph * channels);
    for (u32 y = 0; y < ph; ++y)
        for (u32 x = 0; x < pw; ++x) {
            const T* src = &px[(std::size_t(std::min(y, h - 1)) * w + std::min(x, w - 1)) * 4];
            std::copy(src, src + channels, &out[(std::size_t(y) * pw + x) * channels]);
        }
    return out;
}

template <class T>
std::vector<T> select_channels(const std::vector<T>& rgba, u32 channels) {
    std::vector<T> out(rgba.size() / 4 * channels);
    for (std::size_t i = 0, n = rgba.size() / 4; i < n; ++i)
        for (u32 c = 0; c < channels; ++c) out[i * channels + c] = rgba[i * 4 + c];
    return out;
}

Result<std::vector<u8>> encode_bc(codecs::BcEncoder& enc, u32 dxgi, const QuestSourceLevel& lv, codecs::BcQuality quality) {
    std::vector<u8> out;
    u32 pw = 0, ph = 0;
    Status s;
    if (dxgi == kDxgiBc6h) {
        const std::vector<u16> px = padded(lv.rgba16f, lv.width, lv.height, 4, pw, ph);
        s = enc.bc6h_uf16(px, pw, ph, codecs::BcQuality::Normal, out);
    } else {
        const u32 channels = dxgi == kDxgiBc4 ? 1 : dxgi == kDxgiBc5 ? 2 : 4;
        std::vector<u8> px = padded(lv.rgba8, lv.width, lv.height, 4, pw, ph);
        if (channels != 4) px = select_channels(px, channels);
        if (dxgi == kDxgiBc4) s = codecs::encode_bc4_fast(px, pw, ph, out);
        else if (dxgi == kDxgiBc5) s = codecs::encode_bc5_fast(px, pw, ph, out);
        else s = enc.bc7(px, pw, ph, quality, out);
    }
    if (!s.ok()) return Result<std::vector<u8>>(std::vector<Diagnostic>(s.diagnostics().begin(), s.diagnostics().end()));
    return out;
}

std::vector<u8> raw_from_decoded(u32 dxgi, const QuestSourceLevel& lv) {
    const std::size_t n = std::size_t(lv.width) * lv.height;
    std::vector<u8> out;
    if (dxgi == kDxgiR8) {
        out.resize(n);
        for (std::size_t i = 0; i < n; ++i) out[i] = lv.rgba8[i * 4];
    } else {
        out.resize(n * 4);
        for (std::size_t i = 0; i < n; ++i) {
            out[i * 4 + 0] = lv.rgba8[i * 4 + 2];
            out[i * 4 + 1] = lv.rgba8[i * 4 + 1];
            out[i * 4 + 2] = lv.rgba8[i * 4 + 0];
            out[i * 4 + 3] = lv.rgba8[i * 4 + 3];
        }
    }
    return out;
}

enum class Kind : u8 { Color, Normal, Single, Hdr };

struct Stats {
    bool alpha_constant = true, gray = true, normal_like = false;
};

Stats channel_stats(const QuestSourceLevel& lv, bool srgb) {
    Stats st;
    const std::size_t n = std::size_t(lv.width) * lv.height;
    std::size_t unit = 0;
    double z_sum = 0;
    for (std::size_t i = 0; i < n; ++i) {
        const u8* p = &lv.rgba8[i * 4];
        if (p[3] != lv.rgba8[3]) st.alpha_constant = false;
        if (p[0] != p[1] || p[1] != p[2]) st.gray = false;
        const double x = p[0] / 127.5 - 1, y = p[1] / 127.5 - 1, z = p[2] / 127.5 - 1;
        if (std::abs(std::sqrt(x * x + y * y + z * z) - 1) < 0.12) ++unit;
        z_sum += z;
    }
    st.normal_like = !srgb && st.alpha_constant && !st.gray && n > 0 && unit >= n * 95 / 100 && z_sum / double(n) >= 0.6;
    return st;
}

struct Metrics {
    double psnr = kPerfectTileDb, p5 = kPerfectTileDb, mean_angle = 0, max_tile_angle = 0;
};

// Level 0 of every slice, `pc` decoded through the PC decoder (rows of `pw` texels, values 0..1 in the stored space).
struct Pair {
    const QuestSourceLevel* ref;
    std::vector<f32> pc;
    u32 pw;
};

Metrics measure_ldr(const std::vector<Pair>& pairs, std::span<const int> channels) {
    double se = 0, n = 0;
    std::vector<double> tiles;
    for (const Pair& p : pairs) {
        const u32 w = p.ref->width, h = p.ref->height;
        for (u32 ty = 0; ty < h; ty += kTile)
            for (u32 tx = 0; tx < w; tx += kTile) {
                double tse = 0, tn = 0;
                for (u32 y = ty; y < std::min(h, ty + kTile); ++y)
                    for (u32 x = tx; x < std::min(w, tx + kTile); ++x)
                        for (const int c : channels) {
                            const double d = double(p.ref->rgba8[(std::size_t(y) * w + x) * 4 + c]) -
                                             std::round(double(p.pc[(std::size_t(y) * p.pw + x) * 4 + c]) * 255.0);
                            tse += d * d;
                            tn += 1;
                        }
                se += tse;
                n += tn;
                tiles.push_back(psnr(tse, tn, 255.0));
            }
    }
    Metrics m;
    m.psnr = psnr(se, n, 255.0);
    m.p5 = percentile5(tiles);
    return m;
}

void normal_of(double r, double g, double out[3]) {
    out[0] = r * 2 - 1;
    out[1] = g * 2 - 1;
    out[2] = std::sqrt(std::max(0.0, 1 - out[0] * out[0] - out[1] * out[1]));
    const double len = std::sqrt(out[0] * out[0] + out[1] * out[1] + out[2] * out[2]);
    for (int i = 0; i < 3; ++i) out[i] /= len > 0 ? len : 1;
}

Metrics measure_normal(const std::vector<Pair>& pairs) {
    double sum = 0, n = 0, worst = 0;
    for (const Pair& p : pairs) {
        const u32 w = p.ref->width, h = p.ref->height;
        for (u32 ty = 0; ty < h; ty += kTile)
            for (u32 tx = 0; tx < w; tx += kTile) {
                double tsum = 0, tn = 0;
                for (u32 y = ty; y < std::min(h, ty + kTile); ++y)
                    for (u32 x = tx; x < std::min(w, tx + kTile); ++x) {
                        const u8* r = &p.ref->rgba8[(std::size_t(y) * w + x) * 4];
                        const f32* d = &p.pc[(std::size_t(y) * p.pw + x) * 4];
                        double a[3], b[3];
                        normal_of(r[0] / 255.0, r[1] / 255.0, a);
                        normal_of(d[0], d[1], b);
                        const double dot = std::clamp(a[0] * b[0] + a[1] * b[1] + a[2] * b[2], -1.0, 1.0);
                        tsum += std::acos(dot) * 57.29577951308232;
                        tn += 1;
                    }
                sum += tsum;
                n += tn;
                worst = std::max(worst, tsum / tn);
            }
    }
    Metrics m;
    m.mean_angle = n > 0 ? sum / n : 0;
    m.max_tile_angle = worst;
    return m;
}

double hdr_log(double v) { return std::log2(1.0 + std::max(0.0, v)); }

Metrics measure_hdr(const std::vector<Pair>& pairs) {
    double se = 0, n = 0, peak = 1e-6;
    std::vector<std::pair<double, double>> tile_se;   // (se, n), turned into dB once the peak is known
    for (const Pair& p : pairs) {
        const u32 w = p.ref->width, h = p.ref->height;
        for (u32 ty = 0; ty < h; ty += kTile)
            for (u32 tx = 0; tx < w; tx += kTile) {
                double tse = 0, tn = 0;
                for (u32 y = ty; y < std::min(h, ty + kTile); ++y)
                    for (u32 x = tx; x < std::min(w, tx + kTile); ++x)
                        for (int c = 0; c < 3; ++c) {
                            const double r = hdr_log(codecs::half_to_float(p.ref->rgba16f[(std::size_t(y) * w + x) * 4 + c]));
                            const double d = hdr_log(p.pc[(std::size_t(y) * p.pw + x) * 4 + c]);
                            peak = std::max(peak, r);
                            tse += (r - d) * (r - d);
                            tn += 1;
                        }
                se += tse;
                n += tn;
                tile_se.emplace_back(tse, tn);
            }
    }
    std::vector<double> tiles;
    for (const auto& [tse, tn] : tile_se) tiles.push_back(psnr(tse, tn, peak));
    Metrics m;
    m.psnr = psnr(se, n, peak);
    m.p5 = percentile5(tiles);
    return m;
}

std::string fmt_db(const char* what, double v) {
    char buf[64];
    std::snprintf(buf, sizeof buf, "%s %.2f", what, v);
    return buf;
}

std::string_view dxgi_name(u32 dxgi) {
    switch (dxgi) {
        case kDxgiRgba16F: return "R16G16B16A16_FLOAT";
        case kDxgiR11G11B10F: return "R11G11B10_FLOAT";
        case kDxgiR8: return "R8_UNORM";
        case kDxgiBc4: return "BC4_UNORM";
        case kDxgiBc5: return "BC5_UNORM";
        case kDxgiBgra8: return "B8G8R8A8_UNORM";
        case kDxgiBgra8Srgb: return "B8G8R8A8_UNORM_SRGB";
        case kDxgiBc6h: return "BC6H_UF16";
        case kDxgiBc7: return "BC7_UNORM";
        case kDxgiBc7Srgb: return "BC7_UNORM_SRGB";
        default: return "?";
    }
}

// One candidate format for every image; level 0 of each slice is judged.
struct Trial {
    u32 dxgi = 0;
    std::vector<std::vector<u8>> images;
    Metrics metrics;
    bool pass = false;
};

Result<Trial> try_bc(u32 dxgi, Kind kind, const std::vector<QuestSourceLevel>& decoded, const QuestTextureHeader& h,
                     bool alpha_constant, codecs::BcQuality quality = codecs::BcQuality::Fast, bool cpu_only = false) {
    Trial t;
    t.dxgi = dxgi;
    // The editor's GPU encoder when it registered one; the fast CPU encoder otherwise.
    const std::unique_ptr<codecs::BcEncoder> encoder = cpu_only ? codecs::make_cpu_bc_encoder() : codecs::make_preferred_bc_encoder();
    for (const QuestSourceLevel& lv : decoded) {
        Result<std::vector<u8>> blocks = encode_bc(*encoder, dxgi, lv, quality);
        if (!blocks.has_value()) return Result<Trial>(std::vector<Diagnostic>(blocks.diagnostics().begin(), blocks.diagnostics().end()));
        t.images.push_back(std::move(blocks.value()));
    }
    std::vector<Pair> pairs;
    for (u32 s = 0; s < h.slices(); ++s) {
        const std::size_t i = std::size_t(s) * h.total_mips;
        const QuestSourceLevel& ref = decoded[i];
        Pair p{&ref, {}, (ref.width + 3) & ~3u};
        const Status st = codecs::decode_bc(dxgi, t.images[i], p.pw, (ref.height + 3) & ~3u, p.pc);
        if (!st.ok()) return Result<Trial>(std::vector<Diagnostic>(st.diagnostics().begin(), st.diagnostics().end()));
        pairs.push_back(std::move(p));
    }
    switch (kind) {
        case Kind::Normal:
            t.metrics = measure_normal(pairs);
            t.pass = t.metrics.mean_angle <= kNormalMeanAngle && t.metrics.max_tile_angle <= kNormalTileAngle;
            break;
        case Kind::Single: {
            static constexpr int kR[] = {0};
            t.metrics = measure_ldr(pairs, kR);
            t.pass = t.metrics.psnr >= kSinglePsnr;
            break;
        }
        case Kind::Hdr:
            t.metrics = measure_hdr(pairs);
            t.pass = t.metrics.psnr >= kHdrLogPsnr;
            break;
        case Kind::Color: {
            static constexpr int kRgb[] = {0, 1, 2}, kRgba[] = {0, 1, 2, 3};
            t.metrics = alpha_constant ? measure_ldr(pairs, kRgb) : measure_ldr(pairs, kRgba);
            t.pass = t.metrics.psnr >= kColorPsnr && t.metrics.p5 >= kColorTileP5;
            break;
        }
    }
    return t;
}

std::string trial_text(const Trial& t, Kind kind) {
    std::string s(dxgi_name(t.dxgi));
    if (kind == Kind::Normal) s += " " + fmt_db("mean", t.metrics.mean_angle) + fmt_db(" deg, worst tile", t.metrics.max_tile_angle) + " deg";
    else s += " " + fmt_db("", t.metrics.psnr).substr(1) + fmt_db(" dB, p5 tile", t.metrics.p5) + " dB";
    return s + (t.pass ? " pass" : " below gate");
}

void put(std::vector<u8>& out, const void* p, std::size_t n) {
    const u8* b = static_cast<const u8*>(p);
    out.insert(out.end(), b, b + n);
}
template <class T>
void put(std::vector<u8>& out, T v) {
    put(out, &v, sizeof v);
}
void put_blob(std::vector<u8>& out, std::span<const u8> b) {
    put<u64>(out, b.size());
    put(out, b.data(), b.size());
}

struct Reader {
    std::span<const u8> b;
    std::size_t at = 0;
    bool ok = true;
    template <class T>
    T get() {
        T v{};
        if (at + sizeof v > b.size()) return ok = false, v;
        std::memcpy(&v, b.data() + at, sizeof v);
        at += sizeof v;
        return v;
    }
    std::vector<u8> blob() {
        const u64 n = get<u64>();
        if (!ok || n > b.size() - at) return ok = false, std::vector<u8>{};
        std::vector<u8> v(b.begin() + at, b.begin() + at + n);
        at += n;
        return v;
    }
};

constexpr u32 kCacheMagic = 0x43314951;   // "QI1C"

std::vector<u8> serialize(const QuestTextureConversion& c) {
    std::vector<u8> out;
    put(out, kCacheMagic);
    put<u8>(out, u8(c.path));
    for (const u32 v : {c.quest_format, c.pc_dxgi, c.width, c.height, c.levels, c.slices}) put(out, v);
    for (const double v : {c.psnr_db, c.tile_p5_db, c.mean_angle_deg, c.max_tile_angle_deg}) put(out, v);
    put<u8>(out, u8(c.exact) | u8(c.below_gate) << 1);
    put_blob(out, std::span(reinterpret_cast<const u8*>(c.reason.data()), c.reason.size()));
    put_blob(out, std::span(reinterpret_cast<const u8*>(c.tried.data()), c.tried.size()));
    put_blob(out, c.resource);
    put_blob(out, c.gpu);
    return out;
}

std::optional<QuestTextureConversion> deserialize(std::span<const u8> bytes) {
    Reader r{bytes};
    if (r.get<u32>() != kCacheMagic) return std::nullopt;
    QuestTextureConversion c;
    c.path = QuestTexturePath(r.get<u8>());
    for (u32* v : {&c.quest_format, &c.pc_dxgi, &c.width, &c.height, &c.levels, &c.slices}) *v = r.get<u32>();
    for (double* v : {&c.psnr_db, &c.tile_p5_db, &c.mean_angle_deg, &c.max_tile_angle_deg}) *v = r.get<double>();
    const u8 flags = r.get<u8>();
    c.exact = flags & 1;
    c.below_gate = flags & 2;
    const std::vector<u8> reason = r.blob(), tried = r.blob();
    c.reason.assign(reason.begin(), reason.end());
    c.tried.assign(tried.begin(), tried.end());
    c.resource = r.blob();
    c.gpu = r.blob();
    if (!r.ok || r.at != bytes.size() || c.path > QuestTexturePath::Unsupported) return std::nullopt;
    return c;
}

constexpr u64 kFnvBasis = 0xCBF29CE484222325ull;
constexpr u32 kEntryMagic = 0x32435451;   // "QTC2"
constexpr std::size_t kEntryHeaderBytes = 4 + 4 * 8;
std::atomic<bool> g_skip_cache_validation{false};

// A cache file: magic, file key, version hash, payload size, payload checksum, then the payload.
std::vector<u8> wrap_entry(u64 file_key, u64 version_hash, const std::vector<u8>& payload) {
    std::vector<u8> out;
    out.reserve(kEntryHeaderBytes + payload.size());
    put(out, kEntryMagic);
    for (const u64 v : {file_key, version_hash, u64(payload.size()), hash_bytes(kFnvBasis, payload)}) put(out, v);
    put(out, payload.data(), payload.size());
    return out;
}

std::optional<QuestTextureConversion> unwrap_entry(std::span<const u8> file, u64 file_key, u64 version_hash) {
    Reader r{file};
    const u32 magic = r.get<u32>();
    const u64 key = r.get<u64>(), version = r.get<u64>(), size = r.get<u64>(), checksum = r.get<u64>();
    if (!r.ok || magic != kEntryMagic || key != file_key || version != version_hash || size != file.size() - kEntryHeaderBytes)
        return std::nullopt;
    const std::span<const u8> payload = file.subspan(kEntryHeaderBytes);
    if (!g_skip_cache_validation && hash_bytes(kFnvBasis, payload) != checksum) return std::nullopt;
    return deserialize(payload);
}

// Unique across threads by the counter and across processes by the random seed.
u64 temp_token() {
    static const u64 seed = u64(std::random_device{}()) << 32 ^ std::random_device{}();
    static std::atomic<u64> counter{0};
    return seed ^ counter.fetch_add(1) * 0x9E3779B97F4A7C15ull;
}

std::optional<u64> parse_hex16(std::string_view s) {
    u64 v = 0;
    if (s.size() != 18 || s.substr(0, 2) != "0x") return std::nullopt;
    const auto [end, ec] = std::from_chars(s.data() + 2, s.data() + s.size(), v, 16);
    if (ec != std::errc{} || end != s.data() + s.size()) return std::nullopt;
    return v;
}

std::optional<std::vector<u8>> read_file(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    if (!in) return std::nullopt;
    return std::vector<u8>(std::istreambuf_iterator<char>(in), {});
}

QuestTextureConversion unsupported(u64 name, std::string reason) {
    QuestTextureConversion c;
    c.name = name;
    c.reason = std::move(reason);
    return c;
}

double ms_since(std::chrono::steady_clock::time_point t0) {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
}

std::optional<u32> same_bits_dxgi(u32 word) noexcept {
    switch (word) {
        case kQuestRawR8: return kDxgiR8;
        case kQuestRawRgba8: return kDxgiBgra8;
        case kQuestRawRgba8Srgb: return kDxgiBgra8Srgb;
        case kQuestRawR11G11B10F: return kDxgiR11G11B10F;
        case kQuestRawRgba16F: return kDxgiRgba16F;
        default: return std::nullopt;
    }
}

// A Quest volume keeps its depth in array_size and its z-slices back to back, one level each. A raw word whose PC
// format holds the same bits becomes a PC 3-D texture with those texels bit for bit, read back to prove it.
QuestTextureConversion convert_quest_volume(u64 name, const QuestTextureHeader& h, std::span<const std::vector<u8>> slices,
                                            std::chrono::steady_clock::time_point t0) {
    const std::optional<u32> dxgi = same_bits_dxgi(h.quest_format);
    if (!dxgi)
        return unsupported(name, "a volume texture in Quest word " + std::to_string(h.quest_format) + ": only raw words with a same-bits PC format are mapped");
    if (h.total_mips != 1) return unsupported(name, "a volume texture of " + std::to_string(h.total_mips) + " levels: PC volumes hold one");
    std::vector<u8> surfaces;
    for (const std::vector<u8>& s : slices) surfaces.insert(surfaces.end(), s.begin(), s.end());
    Result<codecs::TextureResource> built = codecs::texture_volume_resource(*dxgi, h.width, h.height, h.slices(), surfaces);
    if (!built.has_value()) return unsupported(name, first_message(built.diagnostics()));
    QuestTextureConversion c;
    std::string error;
    if (!codecs::author_texture(built.value(), c.resource, c.gpu, error)) return unsupported(name, "the PC writer refused: " + error);
    codecs::TextureReader reader;
    if (!reader.decode(c.resource, c.gpu, error)) return unsupported(name, "the PC volume does not read back: " + error);
    const codecs::TextureResource& r = reader.resource();
    const bool same = r.is_volume != 0 && r.dxgi_format == *dxgi && r.images.size() == 1 && r.images[0].width == h.width &&
                      r.images[0].height == h.height && r.images[0].depth == h.slices() && r.images[0].bytes == surfaces.size() &&
                      std::equal(surfaces.begin(), surfaces.end(), r.image_data(0));
    if (!same) return unsupported(name, "the PC volume reads back other than the Quest texels");
    c.name = name;
    c.path = QuestTexturePath::Converted;
    c.quest_format = h.quest_format;
    c.pc_dxgi = *dxgi;
    c.width = h.width;
    c.height = h.height;
    c.levels = 1;
    c.slices = h.slices();
    c.exact = true;
    c.psnr_db = c.tile_p5_db = kPerfectTileDb;
    c.tried = std::string(dxgi_name(*dxgi)) + " copy";
    c.reason = "volume of depth " + std::to_string(h.slices()) + ": raw word " + std::to_string(h.quest_format) + " copied to a 3-D PC texture with the same bits";
    c.decode_ms = ms_since(t0);
    return c;
}

}  // namespace

std::optional<Footprint> quest_word_footprint(u32 word) noexcept {
    static constexpr Footprint kOrder[] = {{4, 4}, {5, 4}, {5, 5}, {6, 5}, {6, 6}, {8, 5}, {8, 6}, {8, 8}};
    for (const Footprint fp : kOrder)
        if (quest_astc_format(fp, false) == word || quest_astc_format(fp, true) == word) return fp;
    return std::nullopt;
}

bool quest_word_srgb(u32 word) noexcept {
    if (const auto fp = quest_word_footprint(word)) return quest_astc_format(*fp, true) == word;
    return word == kQuestRawRgba8Srgb;
}

Result<QuestTextureHeader> parse_quest_texture_header(std::span<const u8> b) {
    if (b.size() < kHeaderBytes)
        return refused<QuestTextureHeader>("QUEST.TEXTURE.HEADER", std::to_string(b.size()) + " bytes, shorter than the 248-byte header");
    QuestTextureHeader h;
    for (std::size_t i = 0; i < 16; ++i) {
        std::memcpy(&h.streamed_asset[i], b.data() + 8 * i, 8);
        h.mip_size[i] = read_u32(b, 128 + 4 * i);
    }
    u32* const fields[] = {&h.gpu_stream, &h.width,  &h.height, &h.total_mips, &h.array_size, nullptr, &h.quest_format,
                           &h.srgb,       &h.is_array, &h.is_volume, &h.res_width, &h.res_height, &h.res_mips, &h.payload_size};
    for (std::size_t i = 0; i < std::size(fields); ++i)
        if (fields[i]) *fields[i] = read_u32(b, 192 + 4 * i);
    auto bad = [](std::string why) { return refused<QuestTextureHeader>("QUEST.TEXTURE.HEADER", std::move(why)); };
    if (h.width == 0 || h.height == 0 || h.width > 16384 || h.height > 16384)
        return bad("size " + std::to_string(h.width) + "x" + std::to_string(h.height));
    if (h.total_mips == 0 || h.total_mips > 16) return bad(std::to_string(h.total_mips) + " levels");
    if (h.res_mips == 0 || h.res_mips > h.total_mips) return bad(std::to_string(h.res_mips) + " resident levels of " + std::to_string(h.total_mips));
    if (h.slices() > 2048) return bad(std::to_string(h.slices()) + " slices");
    if (h.gpu_stream == 0 && kHeaderBytes + u64(h.payload_size) > b.size())
        return bad("an inline payload of " + std::to_string(h.payload_size) + " bytes runs past the file");
    return h;
}

Result<std::vector<std::vector<u8>>> quest_texture_images(const QuestTextureHeader& h, std::span<const u8> resource,
                                                         std::span<const u8> gpu, const QuestPackfileReader& packfile) {
    using Images = std::vector<std::vector<u8>>;
    auto bad = [](std::string why) { return refused<Images>("QUEST.TEXTURE.IMAGES", std::move(why)); };
    const std::span<const u8> payload = h.gpu_stream ? gpu.first(std::min<std::size_t>(gpu.size(), h.payload_size))
                                                     : resource.subspan(kHeaderBytes, h.payload_size);
    if (payload.size() != h.payload_size)
        return bad("the gpu stream holds " + std::to_string(gpu.size()) + " bytes of a " + std::to_string(h.payload_size) + "-byte payload");
    const u32 streamed = h.total_mips - h.res_mips;
    if (streamed > 0 && h.slices() > 1) return bad("streamed levels on a texture array");
    Images images(std::size_t(h.slices()) * h.total_mips);
    u64 at = 0;
    for (u32 s = 0; s < h.slices(); ++s)
        for (u32 l = 0; l < h.total_mips; ++l) {
            const std::optional<u64> want = image_bytes(h.quest_format, level_dim(h.width, l), level_dim(h.height, l));
            if (!want) return refused<Images>("QUEST.TEXTURE.FORMAT", "Quest format word " + std::to_string(h.quest_format) + " is not one QI1 reads");
            std::vector<u8>& out = images[std::size_t(s) * h.total_mips + l];
            if (l < streamed) {
                const u32 slot = h.total_mips - 1 - l;
                if (h.streamed_asset[slot] == -1) return bad("level " + std::to_string(l) + " is streamed but names no packfile");
                std::optional<std::vector<u8>> bytes = packfile ? packfile(u64(h.streamed_asset[slot])) : std::nullopt;
                if (!bytes) return bad("the packfile of level " + std::to_string(l) + " (" + hex16(u64(h.streamed_asset[slot])) + ") is missing");
                if (bytes->size() != *want)
                    return bad("level " + std::to_string(l) + "'s packfile holds " + std::to_string(bytes->size()) + " bytes, not " + std::to_string(*want));
                out = std::move(*bytes);
                continue;
            }
            if (at + *want > payload.size()) return bad("level " + std::to_string(l) + " of slice " + std::to_string(s) + " runs past the payload");
            out.assign(payload.begin() + at, payload.begin() + at + *want);
            at += *want;
        }
    if (at != payload.size()) return bad("the images use " + std::to_string(at) + " of " + std::to_string(payload.size()) + " payload bytes");
    return images;
}

Result<std::vector<QuestSourceLevel>> decode_quest_texture(const QuestTextureHeader& h, std::span<const std::vector<u8>> images) {
    using Levels = std::vector<QuestSourceLevel>;
    const std::optional<Footprint> fp = quest_word_footprint(h.quest_format);
    const std::optional<u32> bpt = raw_bytes_per_texel(h.quest_format);
    if (!fp && !bpt) return refused<Levels>("QUEST.TEXTURE.FORMAT", "Quest format word " + std::to_string(h.quest_format) + " is not one QI1 reads");
    if (images.size() != std::size_t(h.slices()) * h.total_mips)
        return refused<Levels>("QUEST.TEXTURE.IMAGES", std::to_string(images.size()) + " images for " + std::to_string(h.slices()) + " slices of " +
                                                           std::to_string(h.total_mips) + " levels");
    Levels out;
    out.reserve(images.size());
    for (std::size_t i = 0; i < images.size(); ++i) {
        const u32 l = u32(i % h.total_mips), w = level_dim(h.width, l), ht = level_dim(h.height, l);
        if (fp) {
            Result<QuestSourceLevel> lv = decode_quest_astc(images[i], *fp, quest_word_srgb(h.quest_format), w, ht);
            if (!lv.has_value()) return Result<Levels>(std::vector<Diagnostic>(lv.diagnostics().begin(), lv.diagnostics().end()));
            out.push_back(std::move(lv.value()));
            continue;
        }
        const std::size_t n = std::size_t(w) * ht;
        if (images[i].size() != n * *bpt)
            return refused<Levels>("QUEST.TEXTURE.IMAGES", "image " + std::to_string(i) + " holds " + std::to_string(images[i].size()) + " bytes");
        QuestSourceLevel lv{w, ht, {}, {}};
        const u8* src = images[i].data();
        switch (h.quest_format) {
            case kQuestRawR8:
                lv.rgba8.resize(n * 4);
                for (std::size_t t = 0; t < n; ++t) lv.rgba8[t * 4] = lv.rgba8[t * 4 + 1] = lv.rgba8[t * 4 + 2] = src[t], lv.rgba8[t * 4 + 3] = 255;
                break;
            case kQuestRawRgba8:
            case kQuestRawRgba8Srgb:
                lv.rgba8.resize(n * 4);
                for (std::size_t t = 0; t < n; ++t) {
                    lv.rgba8[t * 4 + 0] = src[t * 4 + 2];
                    lv.rgba8[t * 4 + 1] = src[t * 4 + 1];
                    lv.rgba8[t * 4 + 2] = src[t * 4 + 0];
                    lv.rgba8[t * 4 + 3] = src[t * 4 + 3];
                }
                break;
            case kQuestRawRgba16F:
                lv.rgba16f.resize(n * 4);
                std::memcpy(lv.rgba16f.data(), src, n * 8);
                break;
            case kQuestRawR11G11B10F:
                lv.rgba16f.resize(n * 4);
                for (std::size_t t = 0; t < n; ++t) {
                    u32 bits;
                    std::memcpy(&bits, src + t * 4, 4);
                    unpack_r11g11b10f(bits, &lv.rgba16f[t * 4]);
                    lv.rgba16f[t * 4 + 3] = 0x3C00;
                }
                break;
        }
        out.push_back(std::move(lv));
    }
    return out;
}

std::string_view quest_texture_path_name(QuestTexturePath p) noexcept {
    switch (p) {
        case QuestTexturePath::Twin: return "twin";
        case QuestTexturePath::Converted: return "converted";
        case QuestTexturePath::Unsupported: return "unsupported";
    }
    return "?";
}

std::string quest_texture_cache_version() { return std::string(kConverterVersion) + " | " + std::string(kBcEncoderVersion); }

QuestTextureCache::QuestTextureCache(fs::path dir, std::uint64_t max_bytes, std::string version)
    : dir_(std::move(dir)), max_bytes_(max_bytes),
      version_hash_(hash_bytes(kFnvBasis, std::span(reinterpret_cast<const u8*>(version.data()), version.size()))) {
    if (dir_.empty()) return;
    std::error_code ec;
    fs::create_directories(dir_, ec);
    struct Found {
        fs::file_time_type time;
        u64 file_key;
        std::uint64_t bytes;
    };
    std::vector<Found> found;
    const fs::file_time_type now = fs::file_time_type::clock::now();
    for (fs::directory_iterator it(dir_, ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code fe;
        const fs::path& p = it->path();
        const std::string ext = echo::path_utf8(p.extension());
        const fs::file_time_type time = it->last_write_time(fe);
        if (ext == ".qi1" || (ext == ".tmp" && !fe && now - time > std::chrono::hours(1))) {   // old format; a crashed write
            fs::remove(p, fe);
            continue;
        }
        const std::uint64_t bytes = it->file_size(fe);
        if (ext != ".qtc" || fe) continue;
        if (const std::optional<u64> key = parse_hex16(echo::path_utf8(p.stem()))) found.push_back({time, *key, bytes});
    }
    std::ranges::sort(found, [](const Found& a, const Found& b) { return a.time != b.time ? a.time < b.time : a.file_key < b.file_key; });
    for (const Found& f : found) index_locked(f.file_key, f.bytes);
    evict_locked(std::nullopt);
}

u64 QuestTextureCache::file_key(u64 key) const { return hash_bytes(version_hash_, std::span(reinterpret_cast<const u8*>(&key), sizeof key)); }

fs::path QuestTextureCache::entry_path(u64 file_key) const { return dir_ / (hex16(file_key) + ".qtc"); }

void QuestTextureCache::index_locked(u64 file_key, std::uint64_t bytes) {
    DiskEntry& e = disk_[file_key];
    disk_bytes_ = disk_bytes_ - e.bytes + bytes;
    e.bytes = bytes;
    e.used = ++tick_;
}

void QuestTextureCache::drop_locked(u64 file_key) {
    std::error_code ec;
    fs::remove(entry_path(file_key), ec);
    if (const auto it = disk_.find(file_key); it != disk_.end()) {
        disk_bytes_ -= it->second.bytes;
        disk_.erase(it);
    }
}

void QuestTextureCache::evict_locked(std::optional<u64> keep) {
    if (disk_bytes_ <= max_bytes_) return;
    std::vector<std::pair<std::uint64_t, u64>> by_use;   // last use, file key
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

std::optional<QuestTextureConversion> QuestTextureCache::find(u64 key) {
    if (dir_.empty()) {
        std::lock_guard lock(mutex_);
        if (const auto it = entries_.find(key); it != entries_.end()) {
            ++hits_;
            return it->second;
        }
        ++misses_;
        return std::nullopt;
    }
    const u64 fk = file_key(key);
    const fs::path path = entry_path(fk);
    const std::optional<std::vector<u8>> bytes = read_file(path);   // outside the lock: workers read in parallel
    std::optional<QuestTextureConversion> hit = bytes ? unwrap_entry(*bytes, fk, version_hash_) : std::nullopt;
    std::lock_guard lock(mutex_);
    if (!hit) {
        ++misses_;
        if (bytes) drop_locked(fk);
        return std::nullopt;
    }
    ++hits_;
    index_locked(fk, bytes->size());
    std::error_code ec;
    fs::last_write_time(path, fs::file_time_type::clock::now(), ec);   // the next process's LRU order
    return hit;
}

void QuestTextureCache::store(u64 key, const QuestTextureConversion& c) {
    if (dir_.empty()) {
        std::lock_guard lock(mutex_);
        entries_[key] = c;
        return;
    }
    const u64 fk = file_key(key);
    const std::vector<u8> bytes = wrap_entry(fk, version_hash_, serialize(c));
    if (bytes.size() > max_bytes_) return;
    const fs::path temp = dir_ / (hex16(fk) + "." + hex16(temp_token()) + ".tmp");
    bool written = false;
    {
        std::ofstream out(temp, std::ios::binary | std::ios::trunc);
        out.write(reinterpret_cast<const char*>(bytes.data()), std::streamsize(bytes.size()));
        out.close();
        written = !out.fail();
    }
    std::error_code ec;
    if (written) fs::rename(temp, entry_path(fk), ec);
    if (!written || ec) {
        fs::remove(temp, ec);
        return;
    }
    std::lock_guard lock(mutex_);
    index_locked(fk, bytes.size());
    evict_locked(fk);
}

std::size_t QuestTextureCache::hits() const {
    std::lock_guard lock(mutex_);
    return hits_;
}
std::size_t QuestTextureCache::misses() const {
    std::lock_guard lock(mutex_);
    return misses_;
}
std::uint64_t QuestTextureCache::disk_bytes() const {
    std::lock_guard lock(mutex_);
    return disk_bytes_;
}
void QuestTextureCache::skip_validation_for_tests(bool on) noexcept { g_skip_cache_validation = on; }

Status check_full_size(const QuestTextureHeader& h, u32 pc_dxgi, std::span<const u8> pc_resource, std::span<const u8> pc_gpu) {
    auto bad = [](const char* code, std::string why) { return Status(std::vector<Diagnostic>{refusal(code, std::move(why), "cgtextureresourceWin10")}); };
    codecs::TextureReader reader;
    std::string error;
    if (!reader.decode(std::vector<u8>(pc_resource.begin(), pc_resource.end()), std::vector<u8>(pc_gpu.begin(), pc_gpu.end()), error))
        return bad("QUEST.TEXTURE.PC_DECODE", error);
    const codecs::TextureResource& r = reader.resource();
    if (r.dxgi_format != pc_dxgi) return bad("QUEST.TEXTURE.PC_DECODE", "format " + std::to_string(r.dxgi_format) + ", not " + std::to_string(pc_dxgi));
    auto size = [](u32 w, u32 ht) { return std::to_string(w) + "x" + std::to_string(ht); };
    if (r.full_width != h.width || r.full_height != h.height || r.total_mips != h.total_mips || r.res_mips != h.total_mips ||
        std::max(1u, r.array_size) != h.slices())
        return bad("QUEST.TEXTURE.DOWNSCALED", "PC " + size(r.full_width, r.full_height) + ", " + std::to_string(r.res_mips) + "/" +
                                                   std::to_string(r.total_mips) + " levels resident, " + std::to_string(r.array_size) +
                                                   " slices; Quest " + size(h.width, h.height) + ", " + std::to_string(h.total_mips) +
                                                   " levels, " + std::to_string(h.slices()) + " slices");
    if (r.images.size() != std::size_t(h.slices()) * h.total_mips)
        return bad("QUEST.TEXTURE.DOWNSCALED", std::to_string(r.images.size()) + " images in the PC payload");
    for (const codecs::TextureImage& img : r.images)
        if (img.width != level_dim(h.width, img.level) || img.height != level_dim(h.height, img.level))
            return bad("QUEST.TEXTURE.DOWNSCALED", "level " + std::to_string(img.level) + " is " + size(img.width, img.height));
    return {};
}

QuestTextureConversion convert_quest_texture(u64 name, std::span<const u8> resource, std::span<const u8> gpu,
                                             const QuestPackfileReader& packfile, const QuestTextureHints& hints,
                                             QuestTextureCache* cache) {
    const auto t0 = std::chrono::steady_clock::now();
    Result<QuestTextureHeader> parsed = parse_quest_texture_header(resource);
    if (!parsed.has_value()) return unsupported(name, first_message(parsed.diagnostics()));
    const QuestTextureHeader& h = parsed.value();
    Result<std::vector<std::vector<u8>>> stored = quest_texture_images(h, resource, gpu, packfile);
    if (!stored.has_value()) return unsupported(name, first_message(stored.diagnostics()));
    if (h.is_volume) return convert_quest_volume(name, h, stored.value(), t0);

    const u32 hint_words[] = {u32(hints.use), hints.float_copy_dxgi.value_or(0)};
    u64 key = hash_bytes(kFnvBasis, std::span(reinterpret_cast<const u8*>(hint_words), sizeof hint_words));
    key = hash_bytes(key, resource.first(kHeaderBytes));
    for (const std::vector<u8>& img : stored.value()) key = hash_bytes(key, img);
    if (cache)
        if (auto hit = cache->find(key); hit && hit->path == QuestTexturePath::Converted && hit->quest_format == h.quest_format &&
                                         hit->width == h.width && hit->height == h.height && hit->slices == h.slices()) {
            hit->name = name;
            hit->cache_hit = true;
            hit->decode_ms = ms_since(t0);
            hit->encode_ms = 0;
            return std::move(*hit);
        }

    QuestTextureConversion c;
    c.name = name;
    c.quest_format = h.quest_format;
    c.width = h.width;
    c.height = h.height;
    c.levels = h.total_mips;
    c.slices = h.slices();
    const u32 word = h.quest_format;
    const bool astc = quest_word_footprint(word).has_value();
    const bool lightmap = hints.use == QuestTextureUse::Lightmap;
    std::vector<std::vector<u8>> pc_images;

    // Raw words whose PC twin format holds the same bits are copied: lossless, nothing to judge.
    std::optional<u32> copy_dxgi;
    if (word == kQuestRawR8 && !lightmap) copy_dxgi = kDxgiR8;
    else if (word == kQuestRawRgba8 && !lightmap) copy_dxgi = kDxgiBgra8;
    else if (word == kQuestRawRgba8Srgb && !lightmap) copy_dxgi = kDxgiBgra8Srgb;
    else if (word == kQuestRawR11G11B10F && hints.float_copy_dxgi == kDxgiR11G11B10F) copy_dxgi = kDxgiR11G11B10F;
    else if (word == kQuestRawRgba16F && hints.float_copy_dxgi == kDxgiRgba16F) copy_dxgi = kDxgiRgba16F;

    if (copy_dxgi) {
        c.pc_dxgi = *copy_dxgi;
        c.exact = true;
        c.psnr_db = c.tile_p5_db = kPerfectTileDb;
        c.tried = std::string(dxgi_name(c.pc_dxgi)) + " copy";
        c.reason = "raw word " + std::to_string(word) + " copied to the PC format with the same bits";
        pc_images = std::move(stored.value());
        c.decode_ms = ms_since(t0);
    } else {
        Result<std::vector<QuestSourceLevel>> decoded = decode_quest_texture(h, stored.value());
        if (!decoded.has_value()) return unsupported(name, first_message(decoded.diagnostics()));
        c.decode_ms = ms_since(t0);
        const auto t1 = std::chrono::steady_clock::now();
        const std::vector<QuestSourceLevel>& px = decoded.value();
        const bool hdr = word == kQuestRawRgba16F || word == kQuestRawR11G11B10F;
        if (lightmap && !hdr) return unsupported(name, "an LDR lightmap: the PC lightmap path decodes BC6H only and no LDR-to-BC6H rule is fixed");

        if (hdr) {
            bool alpha_constant = true;
            if (word == kQuestRawRgba16F)
                for (const QuestSourceLevel& lv : px)
                    for (std::size_t t = 3; t < lv.rgba16f.size() && alpha_constant; t += 4) alpha_constant = lv.rgba16f[t] == px[0].rgba16f[3];
            if (!alpha_constant && !lightmap) {
                // BC6H has no alpha: a varying alpha keeps the exact float copy.
                c.pc_dxgi = kDxgiRgba16F;
                c.exact = true;
                c.psnr_db = c.tile_p5_db = kPerfectTileDb;
                c.tried = "R16G16B16A16_FLOAT copy";
                c.reason = "word 32 with a varying alpha keeps the float copy";
                pc_images = std::move(stored.value());
            } else {
                Result<Trial> t = try_bc(kDxgiBc6h, Kind::Hdr, px, h, true);
                if (!t.has_value()) return unsupported(name, first_message(t.diagnostics()));
                c.pc_dxgi = kDxgiBc6h;
                c.psnr_db = t.value().metrics.psnr;
                c.tile_p5_db = t.value().metrics.p5;
                c.below_gate = !t.value().pass;
                c.tried = trial_text(t.value(), Kind::Hdr);
                c.reason = lightmap ? "lightmap: BC6H, the format the PC lightmap path decodes"
                                    : "no PC twin of this word and shape stores raw floats: BC6H";
                pc_images = std::move(t.value().images);
            }
        } else {
            const bool srgb = astc ? quest_word_srgb(word) : false;
            const Stats st = channel_stats(px[0], srgb);
            Kind kind = Kind::Color;
            switch (hints.use) {
                case QuestTextureUse::Normal: kind = Kind::Normal; break;
                case QuestTextureUse::Color: kind = Kind::Color; break;
                case QuestTextureUse::Data: kind = st.gray && st.alpha_constant && !srgb ? Kind::Single : Kind::Color; break;
                default: kind = st.normal_like ? Kind::Normal : st.gray && st.alpha_constant && !srgb ? Kind::Single : Kind::Color;
            }
            const u32 bc = kind == Kind::Normal ? kDxgiBc5 : kind == Kind::Single ? kDxgiBc4 : srgb ? kDxgiBc7Srgb : kDxgiBc7;
            const u32 raw = kind == Kind::Single ? kDxgiR8 : srgb ? kDxgiBgra8Srgb : kDxgiBgra8;
            Result<Trial> t = try_bc(bc, kind, px, h, st.alpha_constant);
            if (!t.has_value()) return unsupported(name, first_message(t.diagnostics()));
            c.tried = trial_text(t.value(), kind);
            // A miss retries on the CPU's Normal search (more partitions, bounded): on a stock 2K map the GPU's
            // Fast measured 36.4 dB where the CPU's Fast gave 44.7.
            if (!t.value().pass && (bc == kDxgiBc7 || bc == kDxgiBc7Srgb)) {
                t = try_bc(bc, kind, px, h, st.alpha_constant, codecs::BcQuality::Normal, true);
                if (!t.has_value()) return unsupported(name, first_message(t.diagnostics()));
                c.tried += "; Normal: " + trial_text(t.value(), kind);
            }
            if (t.value().pass) {
                c.pc_dxgi = bc;
                c.psnr_db = t.value().metrics.psnr;
                c.tile_p5_db = t.value().metrics.p5;
                c.mean_angle_deg = t.value().metrics.mean_angle;
                c.max_tile_angle_deg = t.value().metrics.max_tile_angle;
                pc_images = std::move(t.value().images);
                c.reason = std::string(kind == Kind::Normal ? "normal" : kind == Kind::Single ? "one channel" : "colour") + ": " +
                           std::string(dxgi_name(bc)) + " passes the gate";
            } else {
                c.pc_dxgi = raw;
                c.exact = true;
                c.psnr_db = c.tile_p5_db = kPerfectTileDb;
                c.tried += "; " + std::string(dxgi_name(raw)) + " exact";
                c.reason = std::string(dxgi_name(bc)) + " misses the gate: kept uncompressed";
                for (const QuestSourceLevel& lv : px) pc_images.push_back(raw_from_decoded(raw, lv));
            }
        }
        c.encode_ms = ms_since(t1);
    }

    const auto t2 = std::chrono::steady_clock::now();
    std::vector<u8> surfaces;
    for (const std::vector<u8>& img : pc_images) surfaces.insert(surfaces.end(), img.begin(), img.end());
    Result<codecs::TextureResource> built = codecs::texture_array_resource(c.pc_dxgi, h.width, h.height, h.slices(), h.total_mips, surfaces);
    if (!built.has_value()) return unsupported(name, first_message(built.diagnostics()));
    codecs::TextureResource& res = built.value();
    res.is_array = h.is_array ? 1 : 0;
    std::string error;
    if (!codecs::author_texture(res, c.resource, c.gpu, error)) return unsupported(name, "the PC writer refused: " + error);
    if (const Status full = check_full_size(h, c.pc_dxgi, c.resource, c.gpu); !full.ok())
        return unsupported(name, first_message(std::vector<Diagnostic>(full.diagnostics().begin(), full.diagnostics().end())));
    c.encode_ms += ms_since(t2);
    c.path = QuestTexturePath::Converted;
    if (c.below_gate) c.reason += "; below gate";
    if (cache) cache->store(key, c);
    return c;
}

std::optional<QuestTextureConversion> preview_quest_texture(u64 name, std::span<const u8> resource, std::span<const u8> gpu,
                                                            const QuestPackfileReader& packfile) {
    Result<QuestTextureHeader> parsed = parse_quest_texture_header(resource);
    if (!parsed.has_value()) return std::nullopt;
    const QuestTextureHeader& h = parsed.value();
    const u32 word = h.quest_format;
    const bool hdr = word == kQuestRawRgba16F || word == kQuestRawR11G11B10F;
    if (h.is_volume || (!hdr && !quest_word_footprint(word))) return std::nullopt;
    Result<std::vector<std::vector<u8>>> stored = quest_texture_images(h, resource, gpu, packfile);
    if (!stored.has_value()) return std::nullopt;

    QuestTextureConversion c;
    c.name = name;
    c.quest_format = word;
    c.width = h.width;
    c.height = h.height;
    c.levels = h.total_mips;
    c.slices = h.slices();
    c.exact = true;
    c.psnr_db = c.tile_p5_db = kPerfectTileDb;
    std::vector<std::vector<u8>> pc_images;
    if (hdr) {
        c.pc_dxgi = word == kQuestRawRgba16F ? kDxgiRgba16F : kDxgiR11G11B10F;
        pc_images = std::move(stored.value());
    } else {
        Result<std::vector<QuestSourceLevel>> decoded = decode_quest_texture(h, stored.value());
        if (!decoded.has_value()) return std::nullopt;
        c.pc_dxgi = quest_word_srgb(word) ? kDxgiBgra8Srgb : kDxgiBgra8;
        pc_images.reserve(decoded.value().size());
        for (const QuestSourceLevel& lv : decoded.value()) pc_images.push_back(raw_from_decoded(c.pc_dxgi, lv));
    }
    c.tried = std::string(dxgi_name(c.pc_dxgi)) + " stand-in";
    c.reason = "uncompressed until its compressed conversion is written";

    std::vector<u8> surfaces;
    for (const std::vector<u8>& img : pc_images) surfaces.insert(surfaces.end(), img.begin(), img.end());
    Result<codecs::TextureResource> built = codecs::texture_array_resource(c.pc_dxgi, h.width, h.height, h.slices(), h.total_mips, surfaces);
    if (!built.has_value()) return std::nullopt;
    codecs::TextureResource& res = built.value();
    res.is_array = h.is_array ? 1 : 0;
    std::string error;
    if (!codecs::author_texture(res, c.resource, c.gpu, error)) return std::nullopt;
    if (!check_full_size(h, c.pc_dxgi, c.resource, c.gpu).ok()) return std::nullopt;
    c.path = QuestTexturePath::Converted;
    return c;
}

PcTextureTwins PcTextureTwins::scan(const fs::path& corpus) {
    PcTextureTwins twins;
    std::vector<fs::path> roots{corpus};
    std::error_code ec;
    std::vector<fs::path> subdirs;
    for (const auto& e : fs::directory_iterator(corpus, ec))
        if (e.is_directory(ec)) subdirs.push_back(e.path());
    std::sort(subdirs.begin(), subdirs.end());
    roots.insert(roots.end(), subdirs.begin(), subdirs.end());
    for (const fs::path& root : roots) {
        const fs::path res_dir = root / "cgtextureresourceWin10";
        if (!fs::is_directory(res_dir, ec)) continue;
        fs::path gpu_dir = root / hex16(kPcTextureGpuType);
        if (!fs::is_directory(gpu_dir, ec)) gpu_dir = root / "cgtextureresourceWin10gpu";
        for (const auto& e : fs::directory_iterator(res_dir, ec)) {
            twins.files_.try_emplace(data_name_key(echo::path_utf8(e.path().stem())), e.path(), gpu_dir / e.path().filename());
        }
    }
    return twins;
}

std::optional<std::pair<std::vector<u8>, std::vector<u8>>> PcTextureTwins::read(u64 name) const {
    const auto it = files_.find(name);
    if (it == files_.end()) return std::nullopt;
    std::optional<std::vector<u8>> res = read_file(it->second.first);
    if (!res) return std::nullopt;
    std::optional<std::vector<u8>> gpu = read_file(it->second.second);
    return std::make_pair(std::move(*res), gpu ? std::move(*gpu) : std::vector<u8>{});
}

std::vector<QuestTextureConversion> import_quest_textures(const QuestSource& quest, const PcTextureTwins& twins, std::span<const u64> names,
                                                          const std::function<QuestTextureHints(u64)>& hints, QuestTextureCache* cache,
                                                          unsigned workers) {
    std::vector<QuestTextureConversion> out(names.size());
    const std::optional<AndroidKey> res_type = to_android(Win10Key{kPcTextureType, 0});
    const std::optional<AndroidKey> gpu_type = to_android(Win10Key{kPcTextureGpuType, 0});
    const std::optional<AndroidKey> pack_type = to_android(Win10Key{kPcTexturePackType, 0});
    if (!res_type || !gpu_type || !pack_type) {
        for (std::size_t i = 0; i < names.size(); ++i) out[i] = unsupported(names[i], "the swap table has no Android texture types");
        return out;
    }
    std::mutex quest_mutex;   // QuestSource keeps a frame cache; reads are serialized, conversions are not
    auto quest_read = [&](u64 type, u64 name) -> std::optional<std::vector<u8>> {
        std::lock_guard lock(quest_mutex);
        if (!quest.has(AndroidKey{type, name})) return std::nullopt;
        Result<std::vector<u8>> r = quest.read(AndroidKey{type, name});
        if (!r.has_value()) return std::nullopt;
        return std::move(r.value());
    };

    // Role-derived float copy: (word, is_array) -> the PC formats of this level's twins with that Quest word and shape.
    std::map<std::pair<u32, u32>, std::set<u32>> float_twins;
    for (const u64 name : names) {
        if (!twins.has(name)) continue;
        const std::optional<std::vector<u8>> q = quest_read(res_type->type, name);
        if (!q) continue;
        const Result<QuestTextureHeader> qh = parse_quest_texture_header(*q);
        if (!qh.has_value() || (qh.value().quest_format != kQuestRawR11G11B10F && qh.value().quest_format != kQuestRawRgba16F)) continue;
        const auto pc = twins.read(name);
        if (pc && pc->first.size() >= 220) float_twins[{qh.value().quest_format, qh.value().is_array ? 1u : 0u}].insert(read_u32(pc->first, 216));
    }
    auto float_copy = [&](u32 word, u32 is_array) -> std::optional<u32> {
        const auto it = float_twins.find({word, is_array});
        const u32 raw = word == kQuestRawR11G11B10F ? kDxgiR11G11B10F : kDxgiRgba16F;
        if (it == float_twins.end() || it->second != std::set<u32>{raw}) return std::nullopt;
        return raw;
    };

    std::atomic<std::size_t> next{0};
    auto work = [&] {
        for (std::size_t i = next++; i < names.size(); i = next++) {
            const u64 name = names[i];
            if (twins.has(name)) {
                auto pc = twins.read(name);
                if (!pc) {
                    out[i] = unsupported(name, "the PC original could not be read");
                    continue;
                }
                QuestTextureConversion& c = out[i];
                c.name = name;
                c.path = QuestTexturePath::Twin;
                c.exact = true;
                c.reason = "the PC original (no second lossy step)";
                if (pc->first.size() >= 232) {
                    c.width = read_u32(pc->first, 196);
                    c.height = read_u32(pc->first, 200);
                    c.levels = read_u32(pc->first, 204);
                    c.slices = std::max(1u, read_u32(pc->first, 208));
                    c.pc_dxgi = read_u32(pc->first, 216);
                }
                c.resource = std::move(pc->first);
                c.gpu = std::move(pc->second);
                continue;
            }
            const std::optional<std::vector<u8>> resource = quest_read(res_type->type, name);
            if (!resource) {
                out[i] = unsupported(name, "not in the Quest source");
                continue;
            }
            const std::vector<u8> gpu = quest_read(gpu_type->type, name).value_or(std::vector<u8>{});
            QuestTextureHints hint = hints ? hints(name) : QuestTextureHints{};
            if (!hint.float_copy_dxgi)
                if (const Result<QuestTextureHeader> qh = parse_quest_texture_header(*resource); qh.has_value())
                    hint.float_copy_dxgi = float_copy(qh.value().quest_format, qh.value().is_array ? 1u : 0u);
            const QuestPackfileReader packfile = [&](u64 asset) { return quest_read(pack_type->type, asset); };
            out[i] = convert_quest_texture(name, *resource, gpu, packfile, hint, cache);
        }
    };
    run_on_workers(std::min<unsigned>(workers ? workers : worker_cap(), unsigned(names.size())), [&](unsigned, unsigned) { work(); });
    return out;
}

std::string quest_texture_import_header() {
    return "name\tpath\tquest_word\tpc_format\tsize\tlevels\tslices\tpsnr_db\ttile_p5_db\tmean_deg\tworst_tile_deg\tcache\tdecode_ms\tencode_ms\ttried\treason";
}

std::string quest_texture_import_row(const QuestTextureConversion& c) {
    char nums[256];
    std::snprintf(nums, sizeof nums, "%ux%u\t%u\t%u\t%.2f\t%.2f\t%.3f\t%.3f\t%s\t%.1f\t%.1f", c.width, c.height, c.levels, c.slices, c.psnr_db,
                  c.tile_p5_db, c.mean_angle_deg, c.max_tile_angle_deg, c.cache_hit ? "hit" : "miss", c.decode_ms, c.encode_ms);
    return hex16(c.name) + "\t" + std::string(quest_texture_path_name(c.path)) + "\t" + std::to_string(c.quest_format) + "\t" +
           (c.pc_dxgi ? std::to_string(c.pc_dxgi) + " " + std::string(dxgi_name(c.pc_dxgi)) : std::string("-")) + "\t" + nums + "\t" + c.tried + "\t" + c.reason;
}

}  // namespace echo::quest
