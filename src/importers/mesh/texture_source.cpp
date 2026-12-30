#include "texture_source.hpp"

#include <echo/codecs/texture_author.hpp>

#include <algorithm>
#include <cmath>
#include <string>
#include <vector>

namespace echo::importers::mesh {
namespace {

Diagnostic blocking(std::string code, std::string message) {
    Diagnostic d;
    d.severity = Severity::Blocking;
    d.code = std::move(code);
    d.message = std::move(message);
    d.subject = "texture";
    return d;
}

float srgb_to_linear(std::uint8_t v) noexcept {
    const float c = static_cast<float>(v) / 255.0f;
    return c <= 0.04045f ? c / 12.92f : std::pow((c + 0.055f) / 1.055f, 2.4f);
}

std::uint8_t linear_to_srgb(float c) noexcept {
    const float clamped = c < 0.0f ? 0.0f : (c > 1.0f ? 1.0f : c);
    const float s = clamped <= 0.0031308f ? clamped * 12.92f
                                          : 1.055f * std::pow(clamped, 1.0f / 2.4f) - 0.055f;
    return static_cast<std::uint8_t>(s * 255.0f + 0.5f);
}

}  // namespace

TextureRole role_of_input(std::string_view input_name) noexcept {
    // The colour-carrying inputs, by name. Everything else is linear data that happens to be stored
    // in a colour-shaped container.
    return (input_name == "basecolor" || input_name == "emissive" || input_name == "specular")
               ? TextureRole::Colour
               : TextureRole::NonColour;
}

namespace {

Result<model::TextureBody> refuse_source(const RgbaImage& image) {
    return Result<model::TextureBody>(std::vector<Diagnostic>{
        blocking("IMP.TEXTURE.SOURCE",
                 "the decoded image is " + std::to_string(image.width) + "x"
                     + std::to_string(image.height) + " with " + std::to_string(image.rgba.size())
                     + " bytes, which is not a complete RGBA8 surface")});
}

bool complete(const RgbaImage& image) {
    return image.width != 0 && image.height != 0
           && image.rgba.size() == static_cast<std::size_t>(image.width) * image.height * 4;
}

struct MipLevel {
    std::uint32_t             width{}, height{};
    std::vector<std::uint8_t> texels;   // 4 bytes per texel, channel order as given
};

enum class MipSpace { Linear, Srgb };

struct BoxTap {
    std::uint32_t source;
    float         weight;
};

// The area each source texel covers under each destination texel. An odd source size puts three
// texels under a destination texel, so the last row and column are averaged in, not dropped.
std::vector<std::vector<BoxTap>> box_taps(std::uint32_t source, std::uint32_t destination) {
    std::vector<std::vector<BoxTap>> taps(destination);
    const double scale = static_cast<double>(source) / destination;
    for (std::uint32_t d = 0; d < destination; ++d) {
        const double lo = d * scale, hi = (d + 1) * scale;
        for (auto s = static_cast<std::uint32_t>(lo); s < source && s < hi; ++s) {
            const double overlap = std::min<double>(s + 1, hi) - std::max<double>(s, lo);
            if (overlap > 1e-9) taps[d].push_back({s, static_cast<float>(overlap / scale)});
        }
    }
    return taps;
}

// Largest first, down to 1x1, box-filtered. sRGB colour is averaged in linear light, alpha is
// linear in every format.
std::vector<MipLevel> mip_chain(std::vector<std::uint8_t> level0, std::uint32_t width,
                                std::uint32_t height, MipSpace space) {
    std::vector<MipLevel> chain;
    chain.push_back({width, height, std::move(level0)});
    while (chain.back().width > 1 || chain.back().height > 1) {
        const std::uint32_t sw = chain.back().width;
        const std::uint32_t sh = chain.back().height;
        const std::uint32_t dw = std::max(sw / 2, 1u);
        const std::uint32_t dh = std::max(sh / 2, 1u);
        const std::vector<std::vector<BoxTap>> columns = box_taps(sw, dw);
        const std::vector<std::vector<BoxTap>> rows = box_taps(sh, dh);
        const std::vector<std::uint8_t>& src = chain.back().texels;
        std::vector<std::uint8_t> dst(static_cast<std::size_t>(dw) * dh * 4, 0);
        for (std::uint32_t y = 0; y < dh; ++y) {
            for (std::uint32_t x = 0; x < dw; ++x) {
                float sum[4] = {0, 0, 0, 0};
                for (const BoxTap& row : rows[y]) {
                    for (const BoxTap& column : columns[x]) {
                        const float         w = row.weight * column.weight;
                        const std::uint8_t* texel = src.data() + (static_cast<std::size_t>(row.source) * sw + column.source) * 4;
                        for (int c = 0; c < 4; ++c) {
                            const float v = c == 3 || space == MipSpace::Linear ? texel[c] : srgb_to_linear(texel[c]);
                            sum[c] += w * v;
                        }
                    }
                }
                std::uint8_t* out = dst.data() + (static_cast<std::size_t>(y) * dw + x) * 4;
                const auto    byte = [](float v) {
                    return static_cast<std::uint8_t>(std::clamp(static_cast<int>(std::lround(v)), 0, 255));
                };
                for (int c = 0; c < 3; ++c) out[c] = space == MipSpace::Srgb ? linear_to_srgb(sum[c]) : byte(sum[c]);
                out[3] = byte(sum[3]);
            }
        }
        chain.push_back({dw, dh, std::move(dst)});
    }
    return chain;
}

Result<model::TextureBody> body_from_chain(model::TextureBody body, std::vector<MipLevel> chain,
                                           const RgbaImage& image) {
    if (chain.size() > codecs::TextureResource::kMaxMips) {
        return Result<model::TextureBody>(std::vector<Diagnostic>{blocking(
            "IMP.TEXTURE.TOO_MANY_MIPS",
            std::to_string(image.width) + "x" + std::to_string(image.height) + " needs "
                + std::to_string(chain.size()) + " mip levels and the resource holds at most "
                + std::to_string(codecs::TextureResource::kMaxMips)
                + "; the source must be reduced before import")});
    }
    // ★ EMITTED SMALLEST-FIRST, which is the frozen contract's order and the resource's own.
    for (std::size_t i = chain.size(); i-- > 0;) {
        model::TextureMip mip;
        mip.width = chain[i].width;
        mip.height = chain[i].height;
        mip.blocks = std::move(chain[i].texels);
        body.mips.push_back(std::move(mip));
    }
    return Result<model::TextureBody>(std::move(body));
}

}  // namespace

Result<model::TextureBody> texture_body_from_rgba(const RgbaImage& image, TextureRole role) {
    if (!complete(image)) return refuse_source(image);

    model::TextureBody body;
    body.dxgi_format = role == TextureRole::Colour ? codecs::kFormatBgra8Srgb
                                                   : codecs::kFormatBgra8Linear;
    body.streaming_disabled = true;   // every level is resident; nothing streams from a packfile

    // ★ B AND R ARE SWAPPED HERE AND NOWHERE ELSE. Both formats are B8G8R8A8; writing RGBA into
    //   them produces a picture that is exactly as sharp, exactly as bright, and has its reds and
    //   blues exchanged -- which no count can see.
    std::vector<std::uint8_t> level(image.rgba.size());
    for (std::size_t i = 0; i < image.rgba.size(); i += 4) {
        level[i + 0] = image.rgba[i + 2];
        level[i + 1] = image.rgba[i + 1];
        level[i + 2] = image.rgba[i + 0];
        level[i + 3] = image.rgba[i + 3];
    }
    const bool srgb = codecs::dxgi_format_is_srgb(body.dxgi_format);
    return body_from_chain(std::move(body), mip_chain(std::move(level), image.width, image.height, srgb ? MipSpace::Srgb : MipSpace::Linear),
                           image);
}

}  // namespace echo::importers::mesh
