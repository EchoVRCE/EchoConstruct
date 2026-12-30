#include <echo/importers/texture_tint.hpp>

#include <echo/codecs/bc_decode.hpp>
#include <echo/codecs/bc_encoder.hpp>
#include <echo/codecs/texture_resource.hpp>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>

namespace echo::importers {
namespace {

constexpr u32 kRgba16Float = 10;
constexpr u32 kR11G11B10Float = 26;
constexpr u32 kR8Unorm = 61;
constexpr u32 kBc1 = 71, kBc1Srgb = 72;
constexpr u32 kBc3 = 77, kBc3Srgb = 78;
constexpr u32 kBgra8 = 87, kBgra8Srgb = 91;
constexpr u32 kBc7 = 98, kBc7Srgb = 99;

// Recolour's scale and the default mode are measured on the largest mip this size or smaller: the box-filtered
// mips keep the mean, and a 4096-square top mip would cost seconds for no visible difference.
constexpr std::size_t kMeasureTexels = 512 * 512;
constexpr f32 kRecolourSaturation = 0.25f;
// HSV saturation is noise on near-black texels, so they do not vote on the mode.
constexpr f32 kDarkestVotingTexel = 0.05f;

Diagnostic blocking(std::string code, std::string message, std::string subject) {
    return {Severity::Blocking, std::move(code), std::move(message), std::move(subject), {}};
}

template <class T>
Result<T> refuse(std::string code, std::string message, std::string subject) {
    return Result<T>(std::vector<Diagnostic>{blocking(std::move(code), std::move(message), std::move(subject))});
}

template <class T>
Result<T> carry(const Status& failed) {
    return Result<T>(std::vector<Diagnostic>(failed.diagnostics().begin(), failed.diagnostics().end()));
}

std::string hex64(u64 v) {
    char buf[24];
    std::snprintf(buf, sizeof buf, "0x%016llX", static_cast<unsigned long long>(v));
    return buf;
}

Status check_chain(const codecs::TextureResource& res, const std::string& subject) {
    if (res.is_volume || res.array_size > 1) {
        return Status({blocking("TEX.DECODE.SHAPE", "Only a single 2-D texture can be read whole; this one is "
                                + std::string(res.is_volume ? "a volume" : "an array of " + std::to_string(res.array_size)) + ".", subject)});
    }
    const u32 total = res.total_mips, resident = res.res_mips;
    if (total == 0 || total > codecs::TextureResource::kMaxMips || resident == 0 || resident > total || res.images.size() < resident) {
        return Status({blocking("TEX.DECODE.HEADER", "The texture states " + std::to_string(total) + " mips with " + std::to_string(resident)
                                + " resident and " + std::to_string(res.images.size()) + " resident images; that is not a chain.", subject)});
    }
    return {};
}

// Mip `level` (0 is full size) as stored: a resident image, else the streamed asset `fetch` reads.
Result<model::TextureMip> read_level(const codecs::TextureResource& res, u32 level, const PackfileFetch& fetch, const std::string& subject) {
    using Out = Result<model::TextureMip>;
    const u32 streamed = res.total_mips - res.res_mips;
    const u32 width = std::max(1u, res.full_width >> level), height = std::max(1u, res.full_height >> level);
    const u64 expected = codecs::dxgi_image_bytes(res.dxgi_format, width, height);
    if (expected == 0) return refuse<model::TextureMip>("TEX.DECODE.FORMAT", "DXGI format " + std::to_string(res.dxgi_format) + " is not a stock texture format.", subject);
    std::vector<u8> bytes;
    if (level < streamed) {
        u64 asset = 0;
        u32 asset_bytes = 0;
        if (!res.streamed_asset_for_level(level, asset, asset_bytes) || !fetch || !fetch(asset, level, bytes)) {
            return refuse<model::TextureMip>("TEX.DECODE.STREAMED_MIP", "Mip " + std::to_string(level) + " (" + std::to_string(width) + "x"
                                             + std::to_string(height) + ") streams from packfile asset " + hex64(asset) + ", which could not be read.", subject);
        }
    } else {
        const std::size_t image = level - streamed;
        const codecs::TextureImage& info = res.images[image];
        const u8* data = res.image_data(image);
        if (info.slice != 0 || info.width != width || info.height != height || data == nullptr) {
            return refuse<model::TextureMip>("TEX.DECODE.HEADER", "Resident image " + std::to_string(image) + " is " + std::to_string(info.width) + "x"
                                             + std::to_string(info.height) + "; mip " + std::to_string(level) + " should be " + std::to_string(width)
                                             + "x" + std::to_string(height) + ".", subject);
        }
        bytes.assign(data, data + info.bytes);
    }
    if (bytes.size() != expected) {
        return refuse<model::TextureMip>(level < streamed ? "TEX.DECODE.STREAMED_MIP" : "TEX.DECODE.HEADER",
                                         "Mip " + std::to_string(level) + " holds " + std::to_string(bytes.size()) + " bytes; " + std::to_string(width)
                                         + "x" + std::to_string(height) + " needs " + std::to_string(expected) + ".", subject);
    }
    return Out(model::TextureMip{width, height, std::move(bytes)});
}

f32 srgb_to_linear(f32 c) {
    return c <= 0.04045f ? c / 12.92f : std::pow((c + 0.055f) / 1.055f, 2.4f);
}

f32 linear_to_srgb(f32 c) {
    return c <= 0.0031308f ? c * 12.92f : 1.055f * std::pow(c, 1.0f / 2.4f) - 0.055f;
}

f32 luminance(f32 r, f32 g, f32 b) { return 0.2126f * r + 0.7152f * g + 0.0722f * b; }

u8 to_byte(f32 v) { return static_cast<u8>(std::lround(std::clamp(v, 0.0f, 1.0f) * 255.0f)); }

u32 round_up4(u32 v) { return (v + 3u) & ~3u; }

bool is_block_format(u32 format) {
    u32 bw = 0, bh = 0, bpb = 0;
    return codecs::dxgi_format_footprint(format, bw, bh, bpb) && bw == 4;
}

f32 r11g11b10_channel(u32 bits, u32 mantissa_bits) {
    const u32 exponent = bits >> mantissa_bits;
    const u32 mantissa = bits & ((1u << mantissa_bits) - 1u);
    const f32 scale = f32(1u << mantissa_bits);
    if (exponent == 0) return std::ldexp(f32(mantissa) / scale, -14);
    if (exponent == 31) return mantissa ? 0.0f : 65504.0f;   // NaN and infinity cannot be tinted; keep them finite
    return std::ldexp(1.0f + f32(mantissa) / scale, int(exponent) - 15);
}

// The texels of one level, in the stored space, cropped to width x height.
Status decode_level(u32 format, std::span<const u8> bytes, u32 width, u32 height, std::vector<f32>& rgba) {
    if (const u64 needed = codecs::dxgi_image_bytes(format, width, height); needed != 0 && bytes.size() != needed) {
        return Status({blocking("TEX.DECODE.SIZE", "A picture of " + std::to_string(width) + "x" + std::to_string(height) + " needs " + std::to_string(needed)
                                + " bytes and holds " + std::to_string(bytes.size()) + ".", "decode_texture")});
    }
    const std::size_t texels = std::size_t(width) * height;
    if (is_block_format(format)) {
        const u32 padded_w = round_up4(width), padded_h = round_up4(height);
        std::vector<f32> padded;
        if (Status s = codecs::decode_bc(format, bytes, padded_w, padded_h, padded); !s.ok()) return s;
        rgba.resize(texels * 4);
        for (u32 y = 0; y < height; ++y)
            std::memcpy(&rgba[std::size_t(y) * width * 4], &padded[std::size_t(y) * padded_w * 4], std::size_t(width) * 4 * sizeof(f32));
        return {};
    }
    rgba.assign(texels * 4, 0.0f);
    for (std::size_t i = 0; i < texels; ++i) {
        f32* out = &rgba[i * 4];
        switch (format) {
            case kBgra8: case kBgra8Srgb:
                out[0] = bytes[i * 4 + 2] / 255.0f, out[1] = bytes[i * 4 + 1] / 255.0f;
                out[2] = bytes[i * 4 + 0] / 255.0f, out[3] = bytes[i * 4 + 3] / 255.0f;
                break;
            case kR8Unorm:
                out[0] = bytes[i] / 255.0f, out[3] = 1.0f;
                break;
            case kR11G11B10Float: {
                u32 bits;
                std::memcpy(&bits, &bytes[i * 4], 4);
                out[0] = r11g11b10_channel(bits & 0x7FFu, 6);
                out[1] = r11g11b10_channel((bits >> 11) & 0x7FFu, 6);
                out[2] = r11g11b10_channel(bits >> 22, 5);
                out[3] = 1.0f;
                break;
            }
            case kRgba16Float:
                for (int c = 0; c < 4; ++c) {
                    u16 half;
                    std::memcpy(&half, &bytes[i * 8 + c * 2], 2);
                    out[c] = codecs::half_to_float(half);
                }
                break;
            default:
                return Status({blocking("TEX.DECODE.FORMAT", "DXGI format " + std::to_string(format) + " has no CPU decoder.",
                                        "decode_texture")});
        }
    }
    return {};
}

// BC1 carries 1-bit alpha only in a block whose first endpoint is not above the second (3-colour mode), at index 3.
bool bc1_uses_alpha(std::span<const u8> blocks) {
    for (std::size_t b = 0; b + 8 <= blocks.size(); b += 8) {
        u16 c0, c1;
        u32 indices;
        std::memcpy(&c0, &blocks[b], 2);
        std::memcpy(&c1, &blocks[b + 2], 2);
        if (c0 > c1) continue;
        std::memcpy(&indices, &blocks[b + 4], 4);
        for (int i = 0; i < 16; ++i)
            if (((indices >> (2 * i)) & 3u) == 3u) return true;
    }
    return false;
}

const DecodedMip& measure_mip(const DecodedChain& chain) {
    std::size_t pick = 0;
    for (std::size_t i = 0; i < chain.mips.size(); ++i)
        if (std::size_t(chain.mips[i].width) * chain.mips[i].height <= kMeasureTexels) pick = i;
    return chain.mips[pick];
}

double mean_recoloured_luminance(const std::vector<f32>& lum, Rgb tint, double k) {
    double sum = 0;
    for (const f32 l : lum) {
        const f32 s = f32(l * k);
        sum += luminance(std::min(1.0f, s * tint.r), std::min(1.0f, s * tint.g), std::min(1.0f, s * tint.b));
    }
    return sum / double(lum.size());
}

// The k of `luminance(base) * tint * k` that keeps the base's mean luminance once channels clip at 1.
// Without clipping k is 1 / luminance(tint); clipping only darkens, so the search climbs from there.
double recolour_scale(const DecodedChain& base, Rgb tint) {
    const f32 tint_luminance = luminance(tint.r, tint.g, tint.b);
    if (tint_luminance <= 0.0f) return 0.0;
    const DecodedMip& mip = measure_mip(base);
    std::vector<f32> lum(std::size_t(mip.width) * mip.height);
    double target = 0;
    for (std::size_t i = 0; i < lum.size(); ++i) {
        const f32* t = &mip.rgba[i * 4];
        lum[i] = std::max(0.0f, luminance(t[0], t[1], t[2]));
        target += lum[i];
    }
    target /= double(lum.size());
    double lo = 1.0 / tint_luminance;
    if (target <= 0.0 || mean_recoloured_luminance(lum, tint, lo) >= target) return lo;
    double hi = lo;
    for (int doubling = 0; doubling < 20; ++doubling) {
        hi *= 2.0;
        if (mean_recoloured_luminance(lum, tint, hi) >= target) break;
        lo = hi;
    }
    if (mean_recoloured_luminance(lum, tint, hi) < target) return hi;   // the tint saturates before the mean is reached
    for (int step = 0; step < 40; ++step) {
        const double mid = 0.5 * (lo + hi);
        (mean_recoloured_luminance(lum, tint, mid) >= target ? hi : lo) = mid;
    }
    return hi;
}

bool tint_in_range(f32 c) { return std::isfinite(c) && c >= 0.0f && c <= 1.0f; }

bool encodable(u32 format) {
    switch (format) {
        case kBc1: case kBc1Srgb: case kBc3: case kBc3Srgb: case kBc7: case kBc7Srgb: case kBgra8: case kBgra8Srgb: return true;
        default: return false;
    }
}

}  // namespace

namespace detail {
bool g_tint_mutant_refuse_format = false;   // must-fail (--mattex6-mutant tex-refuse): a format the CPU cannot encode is refused
bool g_tint_mutant_refuse_range = false;    // must-fail (--mattex6-mutant tint-range): a channel past 0..1 is refused, not clamped
}

Result<model::TextureBody> read_texture_chain(std::span<const u8> header, std::span<const u8> gpu, const PackfileFetch& fetch) {
    codecs::TextureReader reader;
    std::string error;
    if (!reader.decode(std::vector<u8>(header.begin(), header.end()), std::vector<u8>(gpu.begin(), gpu.end()), error))
        return refuse<model::TextureBody>("TEX.DECODE.HEADER", "The texture resource does not decode: " + error, "read_texture_chain");
    const codecs::TextureResource& res = reader.resource();
    if (Status s = check_chain(res, "read_texture_chain"); !s.ok()) return carry<model::TextureBody>(s);
    model::TextureBody body;
    body.dxgi_format = res.dxgi_format;
    body.mips.resize(res.total_mips);
    for (u32 level = 0; level < res.total_mips; ++level) {
        Result<model::TextureMip> mip = read_level(res, level, fetch, "read_texture_chain");
        if (!mip.has_value()) return Result<model::TextureBody>(std::vector<Diagnostic>(mip.diagnostics().begin(), mip.diagnostics().end()));
        body.mips[res.total_mips - 1 - level] = std::move(mip.value());
    }
    return Result<model::TextureBody>(std::move(body));
}

Result<DecodedMip> decode_mip(std::span<const u8> header, std::span<const u8> gpu, const PackfileFetch& fetch, u32 max_side) {
    codecs::TextureReader reader;
    std::string error;
    if (!reader.decode(std::vector<u8>(header.begin(), header.end()), std::vector<u8>(gpu.begin(), gpu.end()), error))
        return refuse<DecodedMip>("TEX.DECODE.HEADER", "The texture resource does not decode: " + error, "decode_mip");
    const codecs::TextureResource& res = reader.resource();
    if (Status s = check_chain(res, "decode_mip"); !s.ok()) return carry<DecodedMip>(s);
    u32 level = 0;
    while (level + 1 < res.total_mips && std::max(res.full_width >> level, res.full_height >> level) > std::max(1u, max_side)) ++level;
    Result<model::TextureMip> stored = read_level(res, level, fetch, "decode_mip");
    if (!stored.has_value()) return Result<DecodedMip>(std::vector<Diagnostic>(stored.diagnostics().begin(), stored.diagnostics().end()));
    DecodedMip mip{stored.value().width, stored.value().height, {}};
    if (Status s = decode_level(res.dxgi_format, stored.value().blocks, mip.width, mip.height, mip.rgba); !s.ok()) return carry<DecodedMip>(s);
    if (codecs::dxgi_format_is_srgb(res.dxgi_format)) {
        for (std::size_t t = 0; t < mip.rgba.size(); t += 4)
            for (int c = 0; c < 3; ++c) mip.rgba[t + c] = srgb_to_linear(mip.rgba[t + c]);
    }
    return Result<DecodedMip>(std::move(mip));
}

Result<DecodedChain> decode_texture(std::span<const u8> header, std::span<const u8> gpu, const PackfileFetch& fetch) {
    Result<model::TextureBody> raw = read_texture_chain(header, gpu, fetch);
    if (!raw.has_value()) return Result<DecodedChain>(std::vector<Diagnostic>(raw.diagnostics().begin(), raw.diagnostics().end()));
    return decode_texture_body(raw.value());
}

Result<DecodedChain> decode_texture_body(const model::TextureBody& body) {
    DecodedChain chain;
    chain.dxgi_format = body.dxgi_format;
    chain.mips.resize(body.mips.size());
    const bool srgb = codecs::dxgi_format_is_srgb(body.dxgi_format);
    const bool bc1 = body.dxgi_format == kBc1 || body.dxgi_format == kBc1Srgb;
    for (std::size_t i = 0; i < body.mips.size(); ++i) {
        const model::TextureMip& stored = body.mips[i];
        DecodedMip& mip = chain.mips[i];
        mip.width = stored.width, mip.height = stored.height;
        if (Status s = decode_level(body.dxgi_format, stored.blocks, stored.width, stored.height, mip.rgba); !s.ok()) return carry<DecodedChain>(s);
        if (srgb) {
            for (std::size_t t = 0; t < mip.rgba.size(); t += 4)
                for (int c = 0; c < 3; ++c) mip.rgba[t + c] = srgb_to_linear(mip.rgba[t + c]);
        }
        if (bc1 && bc1_uses_alpha(stored.blocks)) chain.bc1_alpha = true;
    }
    return Result<DecodedChain>(std::move(chain));
}

const model::TextureMip* body_mip(const model::TextureBody& body, u32 max_side) {
    if (body.mips.empty()) return nullptr;
    const model::TextureMip* pick = &body.mips.front();   // smallest first
    for (const model::TextureMip& mip : body.mips)
        if (std::max(mip.width, mip.height) <= std::max(1u, max_side)) pick = &mip;
    return pick;
}

Result<DecodedMip> decode_body_mip(const model::TextureBody& body, u32 max_side) {
    const model::TextureMip* stored = body_mip(body, max_side);
    if (stored == nullptr) return refuse<DecodedMip>("TEX.DECODE.EMPTY", "The texture has no mips.", "decode_body_mip");
    DecodedMip mip{stored->width, stored->height, {}};
    if (Status s = decode_level(body.dxgi_format, stored->blocks, mip.width, mip.height, mip.rgba); !s.ok()) return carry<DecodedMip>(s);
    if (codecs::dxgi_format_is_srgb(body.dxgi_format)) {
        for (std::size_t t = 0; t < mip.rgba.size(); t += 4)
            for (int c = 0; c < 3; ++c) mip.rgba[t + c] = srgb_to_linear(mip.rgba[t + c]);
    }
    return Result<DecodedMip>(std::move(mip));
}

model::TintMode default_tint_mode(const DecodedChain& base) {
    if (base.mips.empty()) return model::TintMode::Multiply;
    const DecodedMip& mip = measure_mip(base);
    const bool srgb = codecs::dxgi_format_is_srgb(base.dxgi_format);
    double saturation = 0;
    std::size_t voters = 0;
    for (std::size_t i = 0; i + 3 < mip.rgba.size(); i += 4) {
        if (mip.rgba[i + 3] < 0.5f / 255.0f) continue;
        f32 c[3];
        for (int k = 0; k < 3; ++k) {
            const f32 v = std::clamp(mip.rgba[i + k], 0.0f, 1.0f);
            c[k] = srgb ? linear_to_srgb(v) : v;
        }
        const f32 hi = std::max({c[0], c[1], c[2]}), lo = std::min({c[0], c[1], c[2]});
        if (hi < kDarkestVotingTexel) continue;
        saturation += (hi - lo) / hi;
        ++voters;
    }
    return voters != 0 && saturation / double(voters) > kRecolourSaturation ? model::TintMode::Recolour : model::TintMode::Multiply;
}

// A texel's hue (degrees) and HSV saturation, judged on display values.
void hue_and_saturation(const f32 display[3], f32& hue, f32& saturation) {
    const f32 hi = std::max({display[0], display[1], display[2]}), lo = std::min({display[0], display[1], display[2]});
    const f32 chroma = hi - lo;
    saturation = hi > 0.f ? chroma / hi : 0.f;
    if (chroma <= 0.f) {
        hue = 0.f;
        return;
    }
    if (hi == display[0]) hue = 60.f * std::fmod((display[1] - display[2]) / chroma + 6.f, 6.f);
    else if (hi == display[1]) hue = 60.f * ((display[2] - display[0]) / chroma + 2.f);
    else hue = 60.f * ((display[0] - display[1]) / chroma + 4.f);
}

f32 wrap_degrees(f32 d) {
    d = std::fmod(d, 360.f);
    return d < 0.f ? d + 360.f : d;
}

// 1 inside [from_lo, from_hi], falling linearly to 0 over `feather` degrees on either side.
f32 hue_window(f32 hue, const model::HueShift& p) {
    const f32 span = wrap_degrees(p.from_hi - p.from_lo), into = wrap_degrees(hue - p.from_lo);
    if (into <= span) return 1.f;
    const f32 outside = std::min(into - span, 360.f - into);
    return p.feather > 0.f && outside < p.feather ? 1.f - outside / p.feather : 0.f;
}

// Below this saturation a texel's hue is noise; the shift fades out towards it, so white, grey and black stay.
constexpr f32 kHueShiftFullSaturation = 0.15f;

void hue_shifted(const f32 in[3], bool srgb, const model::HueShift& p, f32 out[3]) {
    f32 display[3];
    for (int c = 0; c < 3; ++c) display[c] = srgb ? linear_to_srgb(std::clamp(in[c], 0.f, 1.f)) : std::clamp(in[c], 0.f, 1.f);
    f32 hue = 0.f, saturation = 0.f;
    hue_and_saturation(display, hue, saturation);
    const f32 weight = hue_window(hue, p) * std::min(1.f, saturation / kHueShiftFullSaturation);
    if (weight <= 0.f) {
        std::copy(in, in + 3, out);
        return;
    }
    // The new colour at full value, then scaled to the texel's own luminance.
    const f32 s = std::clamp(saturation * p.sat_scale, 0.f, 1.f), h = wrap_degrees(p.to) / 60.f;
    const f32 x = 1.f - std::fabs(std::fmod(h, 2.f) - 1.f);
    f32 rgb[3] = {0.f, 0.f, 0.f};
    switch (static_cast<int>(h) % 6) {
        case 0: rgb[0] = 1, rgb[1] = x; break;
        case 1: rgb[0] = x, rgb[1] = 1; break;
        case 2: rgb[1] = 1, rgb[2] = x; break;
        case 3: rgb[1] = x, rgb[2] = 1; break;
        case 4: rgb[0] = x, rgb[2] = 1; break;
        default: rgb[0] = 1, rgb[2] = x; break;
    }
    for (f32& v : rgb) {
        v = 1.f - s + s * v;
        if (srgb) v = srgb_to_linear(v);
    }
    const f32 have = luminance(rgb[0], rgb[1], rgb[2]), want = std::max(0.f, luminance(in[0], in[1], in[2]));
    for (int c = 0; c < 3; ++c) out[c] = in[c] + weight * (rgb[c] * want / have - in[c]);
}

f32 hue_degrees(Rgb display) {
    const f32 c[3] = {display.r, display.g, display.b};
    f32 hue = 0.f, saturation = 0.f;
    hue_and_saturation(c, hue, saturation);
    return hue;
}

Result<model::TextureBody> hue_shift_texture(const DecodedChain& base, u32 dxgi_format, const model::HueShift& hue) {
    return tint_texture(base, dxgi_format, Rgb{1, 1, 1}, model::TintMode::HueShift, hue);
}

static Result<model::TextureBody> tint_unit_texture(const DecodedChain& base, u32 dxgi_format, Rgb tint_linear, model::TintMode mode,
                                                    const model::HueShift& hue) {
    if (mode == model::TintMode::Multiply && tint_linear == Rgb{1, 1, 1}) {
        return refuse<model::TextureBody>("TEX.TINT.IDENTITY", "A white Multiply leaves the map unchanged; keep the base texture "
                                          "instead of writing a re-encoded copy of it.", "tint_texture");
    }
    if (!encodable(dxgi_format)) {
        if (detail::g_tint_mutant_refuse_format) {
            return refuse<model::TextureBody>("TEX.TINT.FORMAT", "DXGI format " + std::to_string(dxgi_format)
                                              + " cannot be re-encoded on the CPU; a tint writes BC1, BC3, BC7 or BGRA8.", "tint_texture");
        }
        // Uncompressed BGRA8 holds every decoded texel of every mip, so the copy keeps the game map's full size and detail.
        Result<model::TextureBody> converted =
            tint_unit_texture(base, codecs::dxgi_format_is_srgb(dxgi_format) ? kBgra8Srgb : kBgra8, tint_linear, mode, hue);
        if (converted.has_value()) {
            converted.add({Severity::Info, "TEX.TINT.CONVERTED",
                           "This map's format (DXGI " + std::to_string(dxgi_format) + ") can't be re-encoded here, so the tinted copy is "
                           "stored uncompressed at the game map's full size. It uses more memory; nothing is lost.", "tint_texture", {}});
        }
        return converted;
    }
    if (base.mips.empty() || base.mips.size() > codecs::TextureResource::kMaxMips)
        return refuse<model::TextureBody>("TEX.TINT.BASE", "The base has " + std::to_string(base.mips.size()) + " mips.", "tint_texture");
    for (std::size_t i = 0; i < base.mips.size(); ++i) {
        const DecodedMip& m = base.mips[i];
        const bool grows = i == 0 || (m.width >= base.mips[i - 1].width && m.height >= base.mips[i - 1].height);
        if (m.width == 0 || m.height == 0 || m.rgba.size() != std::size_t(m.width) * m.height * 4 || !grows) {
            return refuse<model::TextureBody>("TEX.TINT.BASE", "Base mip " + std::to_string(i) + " is " + std::to_string(m.width) + "x"
                                              + std::to_string(m.height) + " with " + std::to_string(m.rgba.size())
                                              + " values; mips run smallest first, 4 values a texel.", "tint_texture");
        }
    }

    const bool recolour = mode == model::TintMode::Recolour, hue_shift = mode == model::TintMode::HueShift;
    const f32 k = recolour ? f32(recolour_scale(base, tint_linear)) : 1.0f;
    const bool srgb = codecs::dxgi_format_is_srgb(dxgi_format);
    const bool bc1 = dxgi_format == kBc1 || dxgi_format == kBc1Srgb;
    const bool bgra = dxgi_format == kBgra8 || dxgi_format == kBgra8Srgb;
    const std::unique_ptr<codecs::BcEncoder> encoder = codecs::make_cpu_bc_encoder();

    model::TextureBody body;
    body.dxgi_format = dxgi_format;
    body.streaming_disabled = true;
    body.mips.reserve(base.mips.size());
    std::vector<u8> stored;
    for (const DecodedMip& m : base.mips) {
        const u32 out_w = bgra ? m.width : round_up4(m.width), out_h = bgra ? m.height : round_up4(m.height);
        stored.assign(std::size_t(out_w) * out_h * 4, 0);
        for (u32 y = 0; y < out_h; ++y) {
            for (u32 x = 0; x < out_w; ++x) {
                // Padding repeats the edge texels, so a sub-block mip's block fits only real colours.
                const f32* in = &m.rgba[(std::size_t(std::min(y, m.height - 1)) * m.width + std::min(x, m.width - 1)) * 4];
                f32 rgb[3];
                if (hue_shift) {
                    hue_shifted(in, srgb, hue, rgb);
                } else if (recolour) {
                    const f32 s = std::max(0.0f, luminance(in[0], in[1], in[2])) * k;
                    rgb[0] = s * tint_linear.r, rgb[1] = s * tint_linear.g, rgb[2] = s * tint_linear.b;
                } else {
                    rgb[0] = in[0] * tint_linear.r, rgb[1] = in[1] * tint_linear.g, rgb[2] = in[2] * tint_linear.b;
                }
                u8* out = &stored[(std::size_t(y) * out_w + x) * 4];
                for (int c = 0; c < 3; ++c) {
                    const f32 v = std::clamp(rgb[c], 0.0f, 1.0f);
                    out[bgra ? 2 - c : c] = to_byte(srgb ? linear_to_srgb(v) : v);
                }
                out[3] = to_byte(in[3]);
            }
        }
        model::TextureMip mip;
        mip.width = m.width, mip.height = m.height;
        Status encoded;
        if (bgra) mip.blocks = stored;
        else if (bc1) encoded = encoder->bc1(stored, out_w, out_h, base.bc1_alpha, mip.blocks);
        else if (dxgi_format == kBc3 || dxgi_format == kBc3Srgb) encoded = encoder->bc3(stored, out_w, out_h, mip.blocks);
        else encoded = encoder->bc7(stored, out_w, out_h, codecs::BcQuality::Fast, mip.blocks);
        if (!encoded.ok()) return carry<model::TextureBody>(encoded);
        body.mips.push_back(std::move(mip));
    }
    return Result<model::TextureBody>(std::move(body));
}

Result<model::TextureBody> tint_texture(const DecodedChain& base, u32 dxgi_format, Rgb tint_linear, model::TintMode mode,
                                        const model::HueShift& hue) {
    const Rgb asked = tint_linear;
    // A channel past 0..1 (a typed value, a script's colour) asks for as much or as little as there is.
    if (!detail::g_tint_mutant_refuse_range) {
        tint_linear = {std::clamp(asked.r, 0.f, 1.f), std::clamp(asked.g, 0.f, 1.f), std::clamp(asked.b, 0.f, 1.f)};
    }
    const auto shown = [](Rgb c) {
        char text[96];
        std::snprintf(text, sizeof text, "(%.3g, %.3g, %.3g)", c.r, c.g, c.b);
        return std::string(text);
    };
    if (!tint_in_range(tint_linear.r) || !tint_in_range(tint_linear.g) || !tint_in_range(tint_linear.b)) {
        return refuse<model::TextureBody>("TEX.TINT.RANGE", "This tint colour " + shown(asked) + " has a channel that is not a number, "
                                          "so the map was not tinted. Pick the colour again.", "tint_texture");
    }
    Result<model::TextureBody> tinted = tint_unit_texture(base, dxgi_format, tint_linear, mode, hue);
    if (tinted.has_value() && !(tint_linear == asked)) {
        tinted.add({Severity::Info, "TEX.TINT.CLAMPED",
                    "A tint's red, green and blue each run from 0 to 1, so " + shown(asked) + " was used as " + shown(tint_linear) + ".",
                    "tint_texture", {}});
    }
    return tinted;
}

u64 resident_bytes(const model::TextureBody& body) noexcept {
    u64 total = 0;
    for (const model::TextureMip& mip : body.mips) {
        const u64 bytes = codecs::dxgi_image_bytes(body.dxgi_format, mip.width, mip.height);
        total += bytes != 0 ? bytes : mip.blocks.size();
    }
    return total;
}

}  // namespace echo::importers
