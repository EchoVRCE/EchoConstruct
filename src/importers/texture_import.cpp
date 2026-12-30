#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <echo/importers/texture_import.hpp>
#include <echo/foundation/primitives.hpp>
#include <echo/foundation/hex_key.hpp>
#include <echo/foundation/id_name.hpp>

#include <echo/codecs/bc_decode.hpp>
#include <echo/codecs/material_coverage.hpp>
#include <echo/codecs/platform_types.hpp>
#include <echo/codecs/texture_format_census.hpp>
#include <echo/importers/texture_cache.hpp>
#include <echo/codecs/texture_resource.hpp>

#include <DirectXTex.h>
#include <objbase.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <thread>

namespace echo::importers {
namespace {

using codecs::InputRole;
using detail::ImportMutant;

constexpr u32 kRgba8 = 28, kRgba8Srgb = 29;
constexpr u32 kR8Unorm = 61;
constexpr u32 kBc1 = 71, kBc1Srgb = 72;
constexpr u32 kBc3 = 77, kBc3Srgb = 78;
constexpr u32 kBc4 = 80;
constexpr u32 kBc5 = 83;
constexpr u32 kBc6hUf16 = 95;
constexpr u32 kBgra8 = 87, kBgra8Srgb = 91;
constexpr u32 kBc7 = 98, kBc7Srgb = 99;
constexpr u32 kRgba16Float = 10;
constexpr u32 kR11G11B10Float = 26;

constexpr u32 kMaxSide = 4096;
constexpr u32 kWarnSide = 2048;

Diagnostic note(std::string code, std::string message) { return {Severity::Info, std::move(code), std::move(message), "import_texture", {}}; }

template <class T>
Result<T> refuse(std::string code, std::string message) {
    return Result<T>(std::vector<Diagnostic>{{Severity::Blocking, std::move(code), std::move(message), "import_texture", {}}});
}

std::string hresult(HRESULT hr) {
    char text[16];
    std::snprintf(text, sizeof text, "0x%08lX", static_cast<unsigned long>(hr));
    return text;
}

f32 srgb_to_linear(f32 c) { return c <= 0.04045f ? c / 12.92f : std::pow((c + 0.055f) / 1.055f, 2.4f); }
f32 linear_to_srgb(f32 c) {
    c = std::clamp(c, 0.0f, 1.0f);
    return c <= 0.0031308f ? c * 12.92f : 1.055f * std::pow(c, 1.0f / 2.4f) - 0.055f;
}
u8 to_byte(f32 v) { return static_cast<u8>(std::lround(std::clamp(v, 0.0f, 1.0f) * 255.0f)); }

// An 8-bit source decodes to exact k/255 values; those read a table, anything else takes the curve.
f32 srgb_to_linear_8bit(f32 c) {
    static const std::array<f32, 256> table = [] {
        std::array<f32, 256> t{};
        for (int k = 0; k < 256; ++k) t[k] = srgb_to_linear(f32(k) / 255.0f);
        return t;
    }();
    if (!(c >= 0.0f && c <= 1.0f)) return srgb_to_linear(c);
    const f32 scaled = c * 255.0f;
    const int k = int(scaled + 0.5f);
    return std::abs(scaled - f32(k)) < 1e-3f ? table[k] : srgb_to_linear(c);
}

// to_byte(linear_to_srgb(c)): the count of byte midpoints, taken to linear, at or below c. A 4096-bucket table
// gives the count at the bucket's lower edge; the curve rises under one byte a bucket, so the walk is a step or two.
struct SrgbEncodeTable {
    std::array<f32, 256> midpoints{};   // the 256th is above any c, so the walk stops there
    std::array<u8, 4097> bucket_floor{};
    SrgbEncodeTable() {
        for (int b = 0; b < 255; ++b) midpoints[b] = srgb_to_linear((f32(b) + 0.5f) / 255.0f);
        midpoints[255] = 2.0f;
        for (int i = 0, b = 0; i <= 4096; ++i) {
            while (b < 255 && midpoints[b] <= f32(i) / 4096.0f) ++b;
            bucket_floor[i] = u8(b);
        }
    }
};

u8 linear_to_srgb_byte(f32 c) {
    static const SrgbEncodeTable table;
    if (!(c > 0.0f)) return 0;
    if (c >= 1.0f) return 255;
    int b = table.bucket_floor[int(c * 4096.0f)];
    while (c >= table.midpoints[b]) ++b;
    return u8(b);
}
u32 round_up4(u32 v) { return (v + 3u) & ~3u; }

template <class Row>
void parallel_rows(u32 rows, const Row& row) {
    const u32 workers = std::min<u32>(rows / 16 + 1, codecs::encode_threads());
    if (workers <= 1) {
        for (u32 y = 0; y < rows; ++y) row(y);
        return;
    }
    std::vector<std::jthread> threads;
    for (u32 w = 0; w < workers; ++w)
        threads.emplace_back([&, w] {
            for (u32 y = w; y < rows; y += workers) row(y);
        });
}

struct Image {
    u32              width{}, height{};
    std::vector<f32> rgba;   // row-major, 4 floats per texel
};

// DirectXTex caches one WIC factory for the process. Opening and closing COM around each decode let the last
// CoUninitialize unload WIC under that cached factory, so the next decode called into freed code. The MTA is
// kept for the process's life instead; a thread with no apartment of its own then runs in it.
void keep_com_for_wic() {
    static const HRESULT kept = [] {
        CO_MTA_USAGE_COOKIE cookie{};
        return CoIncrementMTAUsage(&cookie);
    }();
    (void)kept;
}

std::string lower_extension(std::string_view name) {
    const std::size_t dot = name.rfind('.');
    std::string ext(dot == std::string_view::npos ? std::string_view{} : name.substr(dot + 1));
    for (char& c : ext) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return ext;
}

bool single_channel(DXGI_FORMAT f) {
    switch (f) {
        case DXGI_FORMAT_R8_UNORM: case DXGI_FORMAT_R16_UNORM: case DXGI_FORMAT_R16_FLOAT: case DXGI_FORMAT_R32_FLOAT:
        case DXGI_FORMAT_BC4_UNORM: return true;
        default: return false;
    }
}

struct Source {
    Image image;              // stored values: as the file holds them (sRGB-encoded for 8- and 16-bit colour files)
    bool  linear_values{};    // a float file (HDR, float DDS, BC6H): the values are already linear light
};

Result<Source> decode_image(std::span<const u8> file, std::string_view name) {
    const std::string ext = lower_extension(name);
    DirectX::ScratchImage loaded;
    HRESULT hr = E_FAIL;
    // A few hundred packed bytes can declare any size, so the size is read before anything is unpacked.
    constexpr u64 kMaxTexels = 16384ull * 16384ull;
    DirectX::TexMetadata size{};
    if (ext == "dds") hr = DirectX::GetMetadataFromDDSMemory(file.data(), file.size(), DirectX::DDS_FLAGS_NONE, size);
    else if (ext == "tga") hr = DirectX::GetMetadataFromTGAMemory(file.data(), file.size(), DirectX::TGA_FLAGS_NONE, size);
    else if (ext == "hdr") hr = DirectX::GetMetadataFromHDRMemory(file.data(), file.size(), size);
    else {
        keep_com_for_wic();
        hr = DirectX::GetMetadataFromWICMemory(file.data(), file.size(), DirectX::WIC_FLAGS_IGNORE_SRGB, size);
    }
    if (SUCCEEDED(hr) && u64(size.width) * size.height > kMaxTexels) {
        return refuse<Source>("TEX.IMPORT.DECODE", "'" + std::string(name) + "' is " + std::to_string(size.width) + "x" + std::to_string(size.height)
                                                       + "; the largest picture an import takes is 16384x16384.");
    }
    if (ext == "dds") hr = DirectX::LoadFromDDSMemory(file.data(), file.size(), DirectX::DDS_FLAGS_NONE, nullptr, loaded);
    else if (ext == "tga") hr = DirectX::LoadFromTGAMemory(file.data(), file.size(), DirectX::TGA_FLAGS_NONE, nullptr, loaded);
    else if (ext == "hdr") hr = DirectX::LoadFromHDRMemory(file.data(), file.size(), nullptr, loaded);
    else if (ext == "png" || ext == "jpg" || ext == "jpeg" || ext == "bmp" || ext == "tif" || ext == "tiff" || ext == "gif") {
        hr = DirectX::LoadFromWICMemory(file.data(), file.size(), DirectX::WIC_FLAGS_IGNORE_SRGB, nullptr, loaded);
    } else {
        return refuse<Source>("TEX.IMPORT.DECODE", "'" + std::string(name)
                                                       + "' is not an image type the importer reads; use PNG, JPEG, BMP, TIFF, TGA, HDR or DDS.");
    }
    // WIC decodes a truncated PNG's surviving rows without an error; a file that lost its end is refused instead.
    static constexpr u8 kPngEnd[8] = {'I', 'E', 'N', 'D', 0xAE, 0x42, 0x60, 0x82};
    if (ext == "png" && (file.size() < 8 || std::memcmp(file.data() + file.size() - 8, kPngEnd, 8) != 0)) hr = E_FAIL;
    if (FAILED(hr) || loaded.GetImageCount() == 0) {
        return refuse<Source>("TEX.IMPORT.DECODE", "'" + std::string(name) + "' could not be decoded (" + hresult(hr)
                                                       + "); the file may be damaged or use a variant the decoder does not read.");
    }
    DXGI_FORMAT format = loaded.GetImage(0, 0, 0)->format;
    // Read the stored values as they are: this importer decides the colour space from the slot, not the file.
    if (DirectX::IsSRGB(format)) {
        format = DirectX::MakeLinear(format);
        loaded.OverrideFormat(format);
    }
    const DirectX::Image& first = *loaded.GetImage(0, 0, 0);
    DirectX::ScratchImage converted;
    const DirectX::Image* floats = &first;
    if (format != DXGI_FORMAT_R32G32B32A32_FLOAT) {
        hr = DirectX::IsCompressed(format) ? DirectX::Decompress(first, DXGI_FORMAT_R32G32B32A32_FLOAT, converted)
                                           : DirectX::Convert(first, DXGI_FORMAT_R32G32B32A32_FLOAT, DirectX::TEX_FILTER_DEFAULT,
                                                              DirectX::TEX_THRESHOLD_DEFAULT, converted);
        if (FAILED(hr)) {
            return refuse<Source>("TEX.IMPORT.DECODE", "'" + std::string(name) + "' decoded to DXGI format "
                                                           + std::to_string(int(format)) + ", which could not be converted (" + hresult(hr) + ").");
        }
        floats = converted.GetImage(0, 0, 0);
    }
    Source out;
    out.image.width = u32(floats->width);
    out.image.height = u32(floats->height);
    if (out.image.width == 0 || out.image.height == 0 || out.image.width > 65536 || out.image.height > 65536) {
        return refuse<Source>("TEX.IMPORT.DECODE", "'" + std::string(name) + "' is " + std::to_string(out.image.width) + "x"
                                                       + std::to_string(out.image.height) + "; an import must be 1 to 65536 texels a side.");
    }
    out.image.rgba.resize(std::size_t(out.image.width) * out.image.height * 4);
    for (u32 y = 0; y < out.image.height; ++y)
        std::memcpy(&out.image.rgba[std::size_t(y) * out.image.width * 4], floats->pixels + y * floats->rowPitch, std::size_t(out.image.width) * 16);
    const bool grey = single_channel(format);
    const bool has_alpha = DirectX::HasAlpha(format);
    for (std::size_t i = 0; i < out.image.rgba.size(); i += 4) {
        f32* t = &out.image.rgba[i];
        if (grey) t[1] = t[2] = t[0];
        if (!has_alpha) t[3] = 1.0f;
        if (!std::isfinite(t[0]) || !std::isfinite(t[1]) || !std::isfinite(t[2]) || !std::isfinite(t[3])) t[0] = t[1] = t[2] = 0, t[3] = 1;
    }
    out.linear_values = DirectX::FormatDataType(format) == DirectX::FORMAT_TYPE_FLOAT || format == DXGI_FORMAT_BC6H_UF16
                        || format == DXGI_FORMAT_BC6H_SF16;
    return out;
}

TextureAlpha alpha_of(const Image& image) {
    constexpr f32 kHalfStep = 0.5f / 255.f;   // graded: some texel beyond half an 8-bit step from 0 and 1
    bool varies = false;
    for (std::size_t i = 3; i < image.rgba.size(); i += 4) {
        const f32 a = image.rgba[i];
        if (a > kHalfStep && a < 1.f - kHalfStep) return TextureAlpha::Graded;
        varies = varies || a < 1.0f;
    }
    return varies ? TextureAlpha::Binary : TextureAlpha::None;
}

u32 nearest_power_of_two(u32 side) {
    u32 p = 1;
    while (p < side && p < kMaxSide) p <<= 1;
    // p is the first power at or above side: step down when the one below is nearer (in ratio).
    if (p > 1 && p >= side && double(side) / double(p >> 1) < double(p) / double(side)) p >>= 1;
    return std::min(p, kMaxSide);
}

// One output sample's input taps along an axis.
struct Taps {
    std::vector<u32> first;   // per output: offset into index/weight
    std::vector<u32> index;
    std::vector<f32> weight;
};

Taps axis_taps(u32 src, u32 dst, bool nearest) {
    Taps t;
    t.first.reserve(dst + 1);
    const double scale = double(src) / double(dst);
    for (u32 o = 0; o < dst; ++o) {
        t.first.push_back(u32(t.index.size()));
        if (nearest) {
            t.index.push_back(std::min(src - 1, u32((o + 0.5) * scale)));
            t.weight.push_back(1.0f);
        } else if (src == dst) {
            t.index.push_back(o);
            t.weight.push_back(1.0f);
        } else if (dst < src) {
            // Box: each input texel weighs by how much of it the output texel's footprint covers.
            const double a = o * scale, b = (o + 1) * scale;
            for (u32 i = u32(a); i < src && i < b; ++i) {
                const double cover = std::min(b, double(i + 1)) - std::max(a, double(i));
                if (cover > 0) t.index.push_back(i), t.weight.push_back(f32(cover / scale));
            }
        } else {
            // Catmull-Rom, edges clamped.
            const double x = (o + 0.5) * scale - 0.5;
            const double base = std::floor(x);
            const double f = x - base;
            const double w[4] = {((-0.5 * f + 1.0) * f - 0.5) * f, (1.5 * f - 2.5) * f * f + 1.0, ((-1.5 * f + 2.0) * f + 0.5) * f,
                                 (0.5 * f - 0.5) * f * f};
            for (int k = 0; k < 4; ++k) {
                const long long i = std::clamp<long long>(static_cast<long long>(base) - 1 + k, 0, src - 1);
                t.index.push_back(u32(i));
                t.weight.push_back(f32(w[k]));
            }
        }
    }
    t.first.push_back(u32(t.index.size()));
    return t;
}

Image resize(const Image& in, u32 width, u32 height, bool nearest) {
    if (in.width == width && in.height == height) return in;
    const Taps tx = axis_taps(in.width, width, nearest), ty = axis_taps(in.height, height, nearest);
    Image across{width, in.height, std::vector<f32>(std::size_t(width) * in.height * 4)};
    parallel_rows(in.height, [&](u32 y) {
        const f32* src = &in.rgba[std::size_t(y) * in.width * 4];
        f32* dst = &across.rgba[std::size_t(y) * width * 4];
        for (u32 o = 0; o < width; ++o) {
            f32 acc[4]{};
            for (u32 k = tx.first[o]; k < tx.first[o + 1]; ++k)
                for (u32 c = 0; c < 4; ++c) acc[c] += tx.weight[k] * src[std::size_t(tx.index[k]) * 4 + c];
            std::memcpy(dst + std::size_t(o) * 4, acc, sizeof acc);
        }
    });
    Image out{width, height, std::vector<f32>(std::size_t(width) * height * 4)};
    parallel_rows(height, [&](u32 o) {
        f32* dst = &out.rgba[std::size_t(o) * width * 4];
        for (u32 k = ty.first[o]; k < ty.first[o + 1]; ++k) {
            const f32* src = &across.rgba[std::size_t(ty.index[k]) * width * 4];
            const f32 w = ty.weight[k];
            for (std::size_t i = 0; i < std::size_t(width) * 4; ++i) dst[i] += w * src[i];
        }
    });
    return out;
}

void normalise_normals(Image& img) {
    for (std::size_t i = 0; i < img.rgba.size(); i += 4) {
        f32* n = &img.rgba[i];
        const f32 len = std::sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
        if (len > 1e-8f) n[0] /= len, n[1] /= len, n[2] /= len;
        else n[0] = 0, n[1] = 0, n[2] = 1;
    }
}

// The next mip: each texel the mean of its 2x2 (or 2x1) parent texels.
Image half(const Image& in) {
    const u32 w = std::max(1u, in.width / 2), h = std::max(1u, in.height / 2);
    const u32 sx = in.width > 1 ? 2 : 1, sy = in.height > 1 ? 2 : 1;
    const f32 inv = 1.0f / f32(sx * sy);
    Image out{w, h, std::vector<f32>(std::size_t(w) * h * 4)};
    parallel_rows(h, [&](u32 y) {
        for (u32 x = 0; x < w; ++x) {
            f32* dst = &out.rgba[(std::size_t(y) * w + x) * 4];
            for (u32 dy = 0; dy < sy; ++dy)
                for (u32 dx = 0; dx < sx; ++dx) {
                    const f32* src = &in.rgba[((std::size_t(y) * sy + dy) * in.width + std::size_t(x) * sx + dx) * 4];
                    for (u32 c = 0; c < 4; ++c) dst[c] += src[c] * inv;
                }
        }
    });
    return out;
}

void map_rgb(Image& img, f32 (*f)(f32)) {
    parallel_rows(img.height, [&](u32 y) {
        f32* row = &img.rgba[std::size_t(y) * img.width * 4];
        for (u32 x = 0; x < img.width; ++x)
            for (u32 c = 0; c < 3; ++c) row[x * 4 + c] = f(row[x * 4 + c]);
    });
}

bool is_bc7(u32 f) { return f == kBc7 || f == kBc7Srgb; }
bool is_bc1(u32 f) { return f == kBc1 || f == kBc1Srgb; }
bool is_bc3(u32 f) { return f == kBc3 || f == kBc3Srgb; }
bool is_bgra8(u32 f) { return f == kBgra8 || f == kBgra8Srgb; }
bool is_rgba8(u32 f) { return f == kRgba8 || f == kRgba8Srgb; }
bool encodable(u32 f) {
    return is_bc7(f) || is_bc1(f) || is_bc3(f) || is_bgra8(f) || is_rgba8(f) || f == kBc4 || f == kBc5 || f == kBc6hUf16 || f == kR8Unorm;
}

// A mip in the format's stored space, edge-replicated out to whole 4x4 blocks: floats for BC6H, RGBA8 otherwise.
struct Stored {
    u32              width{}, height{};
    std::vector<f32> rgba;
    std::vector<u8>  bytes;
};

Stored to_stored(const Image& mip, u32 format, InputRole role, bool opacity_from_alpha) {
    const bool block = !(is_bgra8(format) || is_rgba8(format) || format == kR8Unorm);
    const bool floats = format == kBc6hUf16;
    const bool normal = role == InputRole::Normal, alpha_in_red = role == InputRole::Opacity && opacity_from_alpha;
    const bool curve = codecs::dxgi_format_is_srgb(format) && !normal;
    Stored s{block ? round_up4(mip.width) : mip.width, block ? round_up4(mip.height) : mip.height, {}, {}};
    if (floats) s.rgba.resize(std::size_t(s.width) * s.height * 4);
    else s.bytes.resize(std::size_t(s.width) * s.height * 4);
    parallel_rows(s.height, [&](u32 y) {
        const f32* row = &mip.rgba[std::size_t(std::min(y, mip.height - 1)) * mip.width * 4];
        for (u32 x = 0; x < s.width; ++x) {
            const f32* t = row + std::size_t(std::min(x, mip.width - 1)) * 4;
            const std::size_t at = (std::size_t(y) * s.width + x) * 4;
            for (u32 c = 0; c < 3; ++c) {
                const bool from_alpha = c == 0 && alpha_in_red;
                const f32 v = from_alpha ? t[3] : normal ? t[c] * 0.5f + 0.5f : t[c];
                const bool curved = curve && !from_alpha;
                if (floats) s.rgba[at + c] = curved ? linear_to_srgb(v) : v;
                else s.bytes[at + c] = curved ? linear_to_srgb_byte(v) : to_byte(v);
            }
            const f32 a = normal ? 1.0f : t[3];
            if (floats) s.rgba[at + 3] = a;
            else s.bytes[at + 3] = to_byte(a);
        }
    });
    return s;
}

Status encode_mip(Stored s, u32 format, bool bc1_alpha, codecs::BcEncoder& cpu, codecs::BcEncoder* gpu, codecs::BcQuality bc7_quality,
                  std::vector<u8>& out, std::vector<Diagnostic>& notes) {
    const std::size_t texels = std::size_t(s.width) * s.height;
    if (format == kBc6hUf16) {
        std::vector<u16> half(texels * 4);
        for (std::size_t i = 0; i < half.size(); ++i) half[i] = codecs::float_to_half((i & 3) == 3 ? 1.0f : std::max(0.0f, s.rgba[i]));
        return cpu.bc6h_uf16(half, s.width, s.height, codecs::BcQuality::Normal, out);
    }
    std::vector<u8> bytes = std::move(s.bytes);
    if (format == kBc4 || format == kR8Unorm) {
        std::vector<u8> r(texels);
        for (std::size_t i = 0; i < texels; ++i) r[i] = bytes[i * 4];
        if (format == kR8Unorm) {
            out = std::move(r);
            return {};
        }
        return codecs::encode_bc4_fast(r, s.width, s.height, out);
    }
    if (format == kBc5) {
        std::vector<u8> rg(texels * 2);
        for (std::size_t i = 0; i < texels; ++i) rg[i * 2] = bytes[i * 4], rg[i * 2 + 1] = bytes[i * 4 + 1];
        return codecs::encode_bc5_fast(rg, s.width, s.height, out);
    }
    if (is_rgba8(format)) {
        out = std::move(bytes);
        return {};
    }
    if (is_bgra8(format)) {
        for (std::size_t i = 0; i < texels; ++i) std::swap(bytes[i * 4], bytes[i * 4 + 2]);
        out = std::move(bytes);
        return {};
    }
    if (is_bc1(format)) return cpu.bc1(bytes, s.width, s.height, bc1_alpha, out);
    if (is_bc3(format)) return cpu.bc3(bytes, s.width, s.height, out);
    if (gpu != nullptr) {
        const Status on_gpu = gpu->bc7(bytes, s.width, s.height, codecs::BcQuality::Fast, out);
        if (on_gpu.ok()) return on_gpu;
        notes.push_back(note("TEX.IMPORT.GPU_FALLBACK", "The GPU BC7 encoder failed (" + on_gpu.diagnostics()[0].message
                                                            + "); this mip was encoded on the CPU instead."));
    }
    return cpu.bc7(bytes, s.width, s.height, bc7_quality, out);
}

u64 body_bytes(const model::TextureBody& body) {
    u64 total = 0;
    for (const model::TextureMip& m : body.mips) total += m.blocks.size();
    return total;
}

std::string megabytes(u64 bytes) {
    char text[32];
    std::snprintf(text, sizeof text, "%.1f MB", double(bytes) / (1024.0 * 1024.0));
    return text;
}

}  // namespace

InputRole input_role(u64 input_name) noexcept { return codecs::shader_input_role(input_name); }

Result<u32> stock_input_format(u64 shaderset, u32 element, u64 input) {
    if (const codecs::InputFormat* row = codecs::census_input_format(shaderset, element, input)) return row->dxgi_format;
    if (const std::optional<u32> any = codecs::census_input_format_any_row(input)) return *any;
    if (const u32 format = target_texture_format(codecs::Platform::Win10, input_role(input), 0); format != 0) return format;
    return refuse<u32>("TEX.IMPORT.NORMAL_FORMAT", "normal-map input " + foundation::id_name(input, foundation::IdKind::Texture)
                                                       + " is not in the texture format census, so its stock format is unknown; "
                                                         "import it on a stock row that binds it.");
}

std::optional<u32> alpha_format_alternative(const CensusSlot& slot) {
    const codecs::InputFormat* own = codecs::census_input_format(slot.shaderset, slot.element, slot.input);
    if (own == nullptr || !is_bc1(own->dxgi_format)) return std::nullopt;
    const bool srgb = codecs::dxgi_format_is_srgb(own->dxgi_format);
    const codecs::InputFormat* best = nullptr;
    int best_rank = -1;
    for (const codecs::InputFormat& row : codecs::texture_format_census()) {
        if (row.input != slot.input || !(is_bc3(row.dxgi_format) || is_bc7(row.dxgi_format)) || codecs::dxgi_format_is_srgb(row.dxgi_format) != srgb) continue;
        const bool same_set = row.shaderset == slot.shaderset;
        const int rank = (same_set ? 2 : 0) + (same_set && row.element == slot.element ? 1 : 0);
        if (best == nullptr || rank > best_rank || (rank == best_rank && row.textures > best->textures)) {
            best = &row;
            best_rank = rank;
        }
    }
    if (best == nullptr) return std::nullopt;
    return best->dxgi_format;
}

namespace {

Result<TextureImportResult> refuse_format(u32 format) {
    return refuse<TextureImportResult>("TEX.IMPORT.FORMAT", "DXGI format " + std::to_string(format)
                                                            + " is not one an import writes (BC1, BC3, BC4, BC5, BC6H, BC7, RGBA8, BGRA8, R8).");
}

// The half of an import after decoding, shared by import_texture and import_texture_pixels. The texels are `work`,
// as a decoder gives them; `request.rgba` is not read.
Result<TextureImportResult> import_pixels(Image work, const PixelImportRequest& request) {
    u32 format = request.dxgi_format;
    const TextureAlpha alpha = alpha_of(work);
    // BC1 keeps only on/off alpha; a gradient goes to the alpha-capable format the census lists for this input.
    if (request.census_slot && is_bc1(format) && alpha != TextureAlpha::None) {
        bool partial = false;
        for (std::size_t i = 3; i < work.rgba.size() && !partial; i += 4) partial = work.rgba[i] > 0.02f && work.rgba[i] < 0.98f;
        if (partial) {
            if (const std::optional<u32> alternative = alpha_format_alternative(*request.census_slot)) format = *alternative;
        }
    }
    TextureImportResult out;
    out.alpha = alpha;
    out.source_width = work.width;
    out.source_height = work.height;

    const bool normal = request.role == InputRole::Normal;
    const bool srgb = codecs::dxgi_format_is_srgb(format);
    if (normal) {
        for (std::size_t i = 0; i < work.rgba.size(); i += 4)
            for (u32 c = 0; c < 3; ++c) work.rgba[i + c] = work.rgba[i + c] * 2.0f - 1.0f;
        normalise_normals(work);
    } else if (srgb && !request.linear) {
        map_rgb(work, srgb_to_linear_8bit);
    }

    const u32 width = nearest_power_of_two(work.width), height = nearest_power_of_two(work.height);
    if (width != work.width || height != work.height) {
        out.notes.push_back(note("TEX.IMPORT.RESIZED", "Resized from " + std::to_string(work.width) + "x" + std::to_string(work.height)
                                                           + " to " + std::to_string(width) + "x" + std::to_string(height)
                                                           + " (each side a power of two, at most 4096)."));
        work = resize(work, width, height, request.mutant == ImportMutant::NearestResize);
        if (normal) normalise_normals(work);
    }

    std::vector<Image> chain;
    chain.push_back(std::move(work));
    while (chain.back().width > 1 || chain.back().height > 1) {
        if (request.mutant == ImportMutant::MipsInStoredSpace && srgb) {
            Image stored = chain.back();
            map_rgb(stored, linear_to_srgb);
            Image next = half(stored);
            map_rgb(next, srgb_to_linear);
            chain.push_back(std::move(next));
            continue;
        }
        chain.push_back(half(chain.back()));
        if (normal) normalise_normals(chain.back());
    }

    bool bc1_alpha = false;
    if (is_bc1(format) && alpha != TextureAlpha::None) {
        bc1_alpha = true;
        out.notes.push_back(note("TEX.IMPORT.BC1_ALPHA", "This slot's format (BC1) keeps only on/off alpha: texels below half "
                                                         "opacity become transparent and the rest opaque."));
    }
    const bool opacity_from_alpha = request.role == InputRole::Opacity && alpha != TextureAlpha::None;
    const std::unique_ptr<codecs::BcEncoder> cpu = codecs::make_cpu_bc_encoder();
    out.body.dxgi_format = format;
    out.body.streaming_disabled = true;
    out.body.mips.resize(chain.size());
    for (std::size_t m = 0; m < chain.size(); ++m) {
        const Image& mip = chain[m];
        model::TextureMip& dst = out.body.mips[chain.size() - 1 - m];
        dst.width = mip.width;
        dst.height = mip.height;
        const Status encoded = encode_mip(to_stored(mip, format, request.role, opacity_from_alpha), format, bc1_alpha, *cpu, request.gpu, request.bc7_quality,
                                          dst.blocks, out.notes);
        if (!encoded.ok()) return Result<TextureImportResult>(std::vector<Diagnostic>(encoded.diagnostics().begin(), encoded.diagnostics().end()));
    }
    out.resident_bytes = body_bytes(out.body);
    if (width > kWarnSide || height > kWarnSide) {
        out.notes.push_back(note("TEX.IMPORT.LARGE", "Above 2048 texels a side: this texture uses " + megabytes(out.resident_bytes)
                                                         + " of video memory, always resident."));
    }
    return out;
}

}  // namespace

Result<TextureImportResult> import_texture(const TextureImportRequest& request) {
    if (!encodable(request.dxgi_format)) return refuse_format(request.dxgi_format);
    Result<Source> decoded = decode_image(request.file, request.file_name);
    if (!decoded.ok()) return Result<TextureImportResult>(std::vector<Diagnostic>(decoded.diagnostics().begin(), decoded.diagnostics().end()));
    PixelImportRequest settings;
    settings.linear = decoded.value().linear_values;
    settings.dxgi_format = request.dxgi_format;
    settings.census_slot = request.census_slot;
    settings.role = request.role;
    settings.gpu = request.gpu;
    settings.bc7_quality = request.bc7_quality;
    settings.mutant = request.mutant;
    return import_pixels(std::move(decoded.value().image), settings);
}

Result<TextureImportResult> import_texture_pixels(const PixelImportRequest& request) {
    if (!encodable(request.dxgi_format)) return refuse_format(request.dxgi_format);
    if (request.width == 0 || request.height == 0 || request.width > 65536 || request.height > 65536
        || request.rgba.size() != std::size_t(request.width) * request.height * 4) {
        return refuse<TextureImportResult>("TEX.IMPORT.PIXELS", std::to_string(request.rgba.size()) + " floats do not make a "
                                                                    + std::to_string(request.width) + "x" + std::to_string(request.height)
                                                                    + " RGBA image of 1 to 65536 texels a side.");
    }
    Image work{request.width, request.height, std::vector<f32>(request.rgba.begin(), request.rgba.end())};
    for (std::size_t i = 0; i < work.rgba.size(); i += 4) {
        f32* t = &work.rgba[i];
        if (!std::isfinite(t[0]) || !std::isfinite(t[1]) || !std::isfinite(t[2]) || !std::isfinite(t[3])) t[0] = t[1] = t[2] = 0, t[3] = 1;
    }
    return import_pixels(std::move(work), request);
}

Result<TextureSourceStamp> texture_source_stamp(const std::filesystem::path& path) {
    std::error_code ec;
    const u64 bytes = std::filesystem::file_size(path, ec);
    if (ec) return refuse<TextureSourceStamp>("TEX.IMPORT.SOURCE", "'" + echo::path_utf8(path) + "' cannot be read: " + ec.message() + ".");
    const auto written = std::filesystem::last_write_time(path, ec);
    if (ec) return refuse<TextureSourceStamp>("TEX.IMPORT.SOURCE", "'" + echo::path_utf8(path) + "' cannot be read: " + ec.message() + ".");
    return TextureSourceStamp{path, bytes, static_cast<u64>(written.time_since_epoch().count())};
}

Result<TextureImportResult> import_texture_file(const std::filesystem::path& path, TextureImportRequest request, TextureSourceStamp* stamp) {
    Result<TextureSourceStamp> before = texture_source_stamp(path);
    if (!before.ok()) return Result<TextureImportResult>(std::vector<Diagnostic>(before.diagnostics().begin(), before.diagnostics().end()));
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    std::vector<u8> bytes(in ? std::size_t(in.tellg()) : 0);
    in.seekg(0);
    in.read(reinterpret_cast<char*>(bytes.data()), std::streamsize(bytes.size()));
    if (!in) return refuse<TextureImportResult>("TEX.IMPORT.SOURCE", "'" + echo::path_utf8(path) + "' could not be read.");
    const std::string name = echo::path_utf8(path.filename());
    request.file = bytes;
    request.file_name = name;
    Result<TextureImportResult> imported = import_texture_cached(request);
    if (imported.ok() && stamp != nullptr) *stamp = before.value();
    return imported;
}

Result<PictureInfo> read_picture_info(const std::filesystem::path& path, u32 small_side) {
    const std::string name = echo::path_utf8(path.filename());
    const Result<std::vector<u8>> bytes = echo::fs_bytes::read_all_bytes(path);
    if (!bytes.has_value()) return refuse<PictureInfo>("TEX.IMPORT.SOURCE", "'" + name + "' could not be read.");
    Result<Source> decoded = decode_image(bytes.value(), name);
    if (!decoded.has_value()) return std::vector<Diagnostic>(decoded.diagnostics().begin(), decoded.diagnostics().end());
    const Image& image = decoded.value().image;
    PictureInfo  info{.width = image.width, .height = image.height};
    info.alpha = alpha_of(image);
    const f32 shrink = std::min(1.0f, f32(small_side) / f32(std::max(image.width, image.height)));
    info.small_width = std::max(1u, u32(std::lround(f32(image.width) * shrink)));
    info.small_height = std::max(1u, u32(std::lround(f32(image.height) * shrink)));
    Image shown = resize(image, info.small_width, info.small_height, false);
    if (decoded.value().linear_values) map_rgb(shown, linear_to_srgb);
    info.small_rgba.reserve(shown.rgba.size() / 4);
    for (std::size_t i = 0; i < shown.rgba.size(); i += 4) {
        const f32* t = &shown.rgba[i];
        info.small_rgba.push_back(u32(to_byte(t[0])) | u32(to_byte(t[1])) << 8 | u32(to_byte(t[2])) << 16 | u32(to_byte(t[3])) << 24);
    }
    return info;
}

Result<keys::MapScopedKey> imported_texture_key(std::string_view level, std::string_view stem, u32 n) {
    return keys::map_scoped(level, "tex/" + std::string(stem) + "/" + std::to_string(n));
}

Result<keys::MapScopedKey> imported_texture_key(std::string_view level, const foundation::HexKey& stem, u32 n) {
    return keys::map_scoped(level, "tex/", stem, "/" + std::to_string(n));
}

Result<std::vector<u8>> export_texture_png(const model::TextureBody& body, InputRole role) {
    if (body.mips.empty()) return refuse<std::vector<u8>>("TEX.EXPORT.PNG", "the texture has no mips to save.");
    const model::TextureMip& mip = body.mips.back();
    const u32 format = body.dxgi_format, w = mip.width, h = mip.height;
    const std::size_t texels = std::size_t(w) * h;
    std::vector<u8> rgba(texels * 4, 255);
    const bool block = format != kBgra8 && format != kBgra8Srgb && !is_rgba8(format) && format != kR8Unorm && format != kRgba16Float
                       && format != kR11G11B10Float;
    if (block) {
        std::vector<f32> decoded;
        const u32 bw = round_up4(w), bh = round_up4(h);
        if (Status s = codecs::decode_bc(format, mip.blocks, bw, bh, decoded); !s.ok())
            return Result<std::vector<u8>>(std::vector<Diagnostic>(s.diagnostics().begin(), s.diagnostics().end()));
        const bool hdr = format == kBc6hUf16;
        for (u32 y = 0; y < h; ++y) {
            for (u32 x = 0; x < w; ++x) {
                const f32* t = &decoded[(std::size_t(y) * bw + x) * 4];
                u8* o = &rgba[(std::size_t(y) * w + x) * 4];
                f32 c[4] = {t[0], t[1], t[2], t[3]};
                if (hdr) for (u32 k = 0; k < 3; ++k) c[k] = linear_to_srgb(c[k]);
                if (format == kBc4) c[1] = c[2] = c[0];
                if (format == kBc5) {
                    const f32 nx = c[0] * 2 - 1, ny = c[1] * 2 - 1;
                    c[2] = role == InputRole::Normal ? std::sqrt(std::max(0.0f, 1.0f - nx * nx - ny * ny)) * 0.5f + 0.5f : 0.0f;
                }
                for (u32 k = 0; k < 4; ++k) o[k] = to_byte(c[k]);
            }
        }
    } else if (format == kR8Unorm) {
        if (mip.blocks.size() < texels) return refuse<std::vector<u8>>("TEX.EXPORT.PNG", "the R8 mip holds fewer bytes than its size needs.");
        for (std::size_t i = 0; i < texels; ++i) rgba[i * 4] = rgba[i * 4 + 1] = rgba[i * 4 + 2] = mip.blocks[i];
    } else if (is_bgra8(format) || is_rgba8(format)) {
        if (mip.blocks.size() < texels * 4) return refuse<std::vector<u8>>("TEX.EXPORT.PNG", "the 8-bit mip holds fewer bytes than its size needs.");
        std::memcpy(rgba.data(), mip.blocks.data(), texels * 4);
        if (is_bgra8(format))
            for (std::size_t i = 0; i < texels; ++i) std::swap(rgba[i * 4], rgba[i * 4 + 2]);
    } else {
        return refuse<std::vector<u8>>("TEX.EXPORT.PNG", "DXGI format " + std::to_string(format) + " cannot be saved as PNG.");
    }
    // Tagged sRGB so image editors show the stored bytes as they are, and re-import reads them back unchanged.
    const DirectX::Image image{w, h, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, std::size_t(w) * 4, texels * 4, rgba.data()};
    DirectX::Blob blob;
    keep_com_for_wic();
    const HRESULT hr = DirectX::SaveToWICMemory(image, DirectX::WIC_FLAGS_NONE, DirectX::GetWICCodec(DirectX::WIC_CODEC_PNG), blob);
    if (FAILED(hr)) return refuse<std::vector<u8>>("TEX.EXPORT.PNG", "the PNG encoder failed (" + hresult(hr) + ").");
    const u8* p = static_cast<const u8*>(blob.GetBufferPointer());
    return std::vector<u8>(p, p + blob.GetBufferSize());
}

}  // namespace echo::importers
