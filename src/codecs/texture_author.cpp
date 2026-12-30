#include <echo/codecs/texture_author.hpp>

#include <algorithm>
#include <cstring>
#include <string>

namespace echo::codecs {
namespace {

Diagnostic blocking(std::string code, std::string message) {
    Diagnostic d;
    d.severity = Severity::Blocking;
    d.code = std::move(code);
    d.message = std::move(message);
    d.subject = "cgtextureresourceWin10";
    return d;
}

template <class T>
Result<T> refuse(std::string code, std::string message) {
    return Result<T>(std::vector<Diagnostic>{blocking(std::move(code), std::move(message))});
}

// DDS_HEADER flags. DDSD_CAPS|HEIGHT|WIDTH|PIXELFORMAT is the required set; MIPMAPCOUNT and the
// size hint are added when they apply, exactly as the corpus carries them.
constexpr std::uint32_t kDdsdCaps = 0x1;
constexpr std::uint32_t kDdsdHeight = 0x2;
constexpr std::uint32_t kDdsdWidth = 0x4;
constexpr std::uint32_t kDdsdPitch = 0x8;
constexpr std::uint32_t kDdsdPixelFormat = 0x1000;
constexpr std::uint32_t kDdsdMipMapCount = 0x20000;
constexpr std::uint32_t kDdsdLinearSize = 0x80000;
constexpr std::uint32_t kDdsCapsTexture = 0x1000;
constexpr std::uint32_t kDdsCapsMipMap = 0x400000;
constexpr std::uint32_t kDdsCapsComplex = 0x8;
constexpr std::uint32_t kDdpfFourCC = 0x4;
constexpr std::uint32_t kDimensionTexture2D = 3;
constexpr std::uint32_t kDimensionTexture3D = 4;
constexpr std::uint32_t kDdsdDepth = 0x800000;
constexpr std::uint32_t kDdsCaps2Volume = 0x200000;

enum class SurfaceStack { Array, Volume };

Result<TextureResource> surface_stack(SurfaceStack stack, std::uint32_t format,
                                      std::uint32_t width, std::uint32_t height,
                                      std::uint32_t count, std::uint32_t mips,
                                      std::span<const std::uint8_t> surfaces) {
    const char* what = stack == SurfaceStack::Array ? "array_size" : "depth";
    std::uint32_t bw = 0;
    std::uint32_t bh = 0;
    std::uint32_t bpb = 0;
    if (!dxgi_format_footprint(format, bw, bh, bpb)) {
        return refuse<TextureResource>(
            "TEX.STACK.FORMAT", "DXGI format " + std::to_string(format)
                                    + " is outside the measured footprint table");
    }
    if (width == 0 || height == 0 || count == 0) {
        return refuse<TextureResource>(
            "TEX.STACK.EMPTY", std::to_string(width) + "x" + std::to_string(height) + " with "
                                   + what + " " + std::to_string(count) + " has no texels");
    }
    if (mips == 0 || mips > TextureResource::kMaxMips
        || (std::max(width, height) >> (mips - 1)) == 0) {
        return refuse<TextureResource>(
            "TEX.STACK.MIPS", std::to_string(mips) + " levels do not fit a "
                                  + std::to_string(width) + "x" + std::to_string(height)
                                  + " chain");
    }
    const std::uint64_t surface_bytes = dxgi_image_bytes(format, width, height);
    std::uint64_t chain_bytes = 0;
    for (std::uint32_t level = 0; level < mips; ++level) {
        chain_bytes += dxgi_image_bytes(format, std::max(1u, width >> level),
                                        std::max(1u, height >> level));
    }
    const std::uint64_t want = chain_bytes * count;
    if (surfaces.size() != want) {
        return refuse<TextureResource>(
            "TEX.STACK.BYTES", std::to_string(surfaces.size()) + " bytes supplied where "
                                   + std::to_string(count) + " surfaces of "
                                   + std::to_string(width) + "x" + std::to_string(height)
                                   + " in " + std::to_string(mips) + " levels need "
                                   + std::to_string(want));
    }
    if (TextureDdsHeader::kBytes + want > 0xFFFFFFFFull) {
        return refuse<TextureResource>("TEX.STACK.TOO_LARGE",
                                       "the payload length does not fit the header's u32");
    }

    const bool volume = stack == SurfaceStack::Volume;
    const bool block_compressed = bw > 1 || bh > 1;
    // The size hint covers ONE surface: a block format's linear size is one slice, a 1x1-block
    // format's pitch is one row. Measured on every stock array and volume.
    const std::uint32_t size_hint =
        block_compressed ? static_cast<std::uint32_t>(surface_bytes) : width * bpb;

    TextureResource res;
    for (std::uint32_t i = 0; i < TextureResource::kMaxMips; ++i) {
        res.streamed_mip_asset[i] = -1;
        res.mip_size[i] = 0xFFFFFFFFu;
    }
    res.gpu_stream = 1;
    res.full_width = width;
    res.full_height = height;
    res.total_mips = mips;
    res.array_size = volume ? 1u : count;
    res.dxgi_format = format;
    res.is_srgb = dxgi_format_is_srgb(format) ? 1u : 0u;
    res.is_array = volume ? 0u : 1u;
    res.is_volume = volume ? 1u : 0u;
    res.res_width = width;
    res.res_height = height;
    res.res_mips = mips;
    res.linear_size = size_hint;

    TextureDdsHeader& dds = res.dds;
    dds.size = 124;
    dds.flags = kDdsdCaps | kDdsdHeight | kDdsdWidth | kDdsdPixelFormat | kDdsdMipMapCount
                | (block_compressed ? kDdsdLinearSize : kDdsdPitch) | (volume ? kDdsdDepth : 0u);
    dds.height = height;
    dds.width = width;
    dds.pitch_or_linear = size_hint;
    dds.depth = volume ? count : 1u;
    dds.mip_count = mips;
    dds.pf_size = 32;
    dds.pf_flags = kDdpfFourCC;
    std::memcpy(dds.fourcc, "DX10", 4);
    dds.caps = kDdsCapsTexture | (mips > 1 ? (kDdsCapsMipMap | kDdsCapsComplex) : 0u);
    dds.caps2 = volume ? kDdsCaps2Volume : 0u;
    dds.dxgi_format = format;
    dds.dimension = volume ? kDimensionTexture3D : kDimensionTexture2D;
    dds.array_size = res.array_size;

    // The layout `TextureReader::decode` computes: a volume is one image of depth N, an array is
    // N slices of depth 1, each slice its whole chain largest first.
    const std::uint32_t slices = volume ? 1u : count;
    res.images.reserve(static_cast<std::size_t>(slices) * mips);
    std::uint64_t offset = TextureDdsHeader::kBytes;
    for (std::uint32_t s = 0; s < slices; ++s) {
        for (std::uint32_t level = 0; level < mips; ++level) {
            TextureImage image;
            image.slice = s;
            image.level = level;
            image.width = std::max(1u, width >> level);
            image.height = std::max(1u, height >> level);
            image.depth = volume ? count : 1u;
            image.offset = offset;
            image.bytes = dxgi_image_bytes(format, image.width, image.height) * image.depth;
            offset += image.bytes;
            res.images.push_back(image);
        }
    }
    res.payload.reserve(TextureDdsHeader::kBytes + want);
    res.payload.assign(TextureDdsHeader::kBytes, 0);
    res.payload.insert(res.payload.end(), surfaces.begin(), surfaces.end());
    res.payload_size = static_cast<std::uint32_t>(res.payload.size());
    return Result<TextureResource>(std::move(res));
}

}  // namespace

Result<TextureResource> texture_array_resource(std::uint32_t dxgi_format, std::uint32_t width,
                                               std::uint32_t height, std::uint32_t array_size,
                                               std::uint32_t mip_levels,
                                               std::span<const std::uint8_t> surfaces) {
    return surface_stack(SurfaceStack::Array, dxgi_format, width, height, array_size, mip_levels,
                         surfaces);
}

Result<TextureResource> texture_volume_resource(std::uint32_t dxgi_format, std::uint32_t width,
                                                std::uint32_t height, std::uint32_t depth,
                                                std::span<const std::uint8_t> surfaces) {
    return surface_stack(SurfaceStack::Volume, dxgi_format, width, height, depth, 1, surfaces);
}

bool levels_are_whole(const model::TextureBody& body) noexcept {
    constexpr std::uint32_t kMostSide = 16384;
    const auto side = [](std::uint32_t pixels) { return pixels >= 1 && pixels <= kMostSide; };
    return body.mips.size() <= TextureResource::kMaxMips && std::ranges::all_of(body.mips, [&](const model::TextureMip& level) {
        return side(level.width) && side(level.height) && !level.blocks.empty()
               && level.blocks.size() == dxgi_image_bytes(body.dxgi_format, level.width, level.height);
    });
}

Result<TextureResource> texture_resource_from_body(const model::TextureBody& body) {
    if (body.mips.empty()) {
        return refuse<TextureResource>("TEX.BODY.NO_MIPS", "a texture body declares no mip levels");
    }
    if (body.mips.size() > TextureResource::kMaxMips) {
        return refuse<TextureResource>(
            "TEX.BODY.TOO_MANY_MIPS",
            std::to_string(body.mips.size()) + " mips exceeds the resource's ceiling of "
                + std::to_string(TextureResource::kMaxMips));
    }
    std::uint32_t bw = 0;
    std::uint32_t bh = 0;
    std::uint32_t bpb = 0;
    if (!dxgi_format_footprint(body.dxgi_format, bw, bh, bpb)) {
        return refuse<TextureResource>(
            "TEX.BODY.FORMAT",
            "DXGI format " + std::to_string(body.dxgi_format)
                + " is outside the footprint table measured over the shipped bucket, so its byte "
                  "size cannot be computed and it will not be guessed at");
    }

    // ★ `mips` IS SMALLEST-FIRST. The last entry is the full-resolution surface; the first is the
    //   1x1 tail. Everything below is written in terms of that and never assumes otherwise.
    const std::size_t levels = body.mips.size();
    const model::TextureMip& largest = body.mips[levels - 1];
    const model::TextureMip& smallest = body.mips[0];
    // ★ NO "THE CHAIN MUST REACH 1x1" RULE, AND THAT IS A CORRECTION. An earlier revision required
    //   it and REFUSED 19 shipped textures whose chain legitimately stops higher -- including
    //   single-level ones, where there is no chain at all. A guard that fails correct input is the
    //   worse failure; the halving relationship below is the real invariant.
    (void)smallest;
    for (std::size_t i = 0; i < levels; ++i) {
        const model::TextureMip& m = body.mips[i];
        const std::uint32_t level = static_cast<std::uint32_t>(levels - 1 - i);
        const std::uint32_t want_w = largest.width >> level ? largest.width >> level : 1u;
        const std::uint32_t want_h = largest.height >> level ? largest.height >> level : 1u;
        if (m.width != want_w || m.height != want_h) {
            return refuse<TextureResource>(
                "TEX.BODY.MIP_CHAIN",
                "mip index " + std::to_string(i) + " is " + std::to_string(m.width) + "x"
                    + std::to_string(m.height) + " where halving from "
                    + std::to_string(largest.width) + "x" + std::to_string(largest.height)
                    + " gives " + std::to_string(want_w) + "x" + std::to_string(want_h));
        }
        const std::uint64_t want_bytes = dxgi_image_bytes(body.dxgi_format, m.width, m.height);
        if (m.blocks.size() != want_bytes) {
            return refuse<TextureResource>(
                "TEX.BODY.MIP_BYTES",
                "mip index " + std::to_string(i) + " holds " + std::to_string(m.blocks.size())
                    + " bytes where the format's footprint needs " + std::to_string(want_bytes));
        }
    }

    TextureResource res;
    res.full_width = largest.width;
    res.full_height = largest.height;
    res.total_mips = static_cast<std::uint32_t>(levels);
    res.array_size = 1;
    res.dxgi_format = body.dxgi_format;
    res.is_srgb = dxgi_format_is_srgb(body.dxgi_format) ? 1u : 0u;
    res.is_array = 0;
    res.is_volume = 0;
    // ★ THE PAYLOAD LIVES IN THE GPU STREAM, and that is a MEASURED default rather than a
    //   preference. `model::TextureBody` does not carry which of the two streams holds the payload
    //   -- a genuine gap in the frozen contract, reported rather than papered over -- so the
    //   authoring path has to choose one. Every shipped texture of the shape this path emits
    //   (fully resident, 2-D, non-array) carries gpu_stream == 1: 112 of 112 in the sampled bucket.
    res.gpu_stream = 1;
    // ★★★ `mip_size[]` IS THE STREAMED PACKFILE'S LENGTH, NOT THE RESIDENT MIP'S BYTE COUNT, AND
    //     GETTING THAT WRONG IS WHAT THE RECONSTRUCTION PROOF CAUGHT. An earlier revision filled
    //     one entry per level from the mip's own size -- a reading the field's own comment
    //     ("0xFFFFFFFF == no such mip") does not contradict and the shipped data flatly does: on
    //     every fully-resident texture measured, EVERY slot is 0xFFFFFFFF, because nothing is
    //     streamed and so no slot names a packfile. An authored texture streams nothing, so the
    //     whole array is the sentinel and the loop that filled it is gone.
    for (std::uint32_t i = 0; i < TextureResource::kMaxMips; ++i) {
        res.streamed_mip_asset[i] = -1;
        res.mip_size[i] = 0xFFFFFFFFu;
    }
    res.res_mips = static_cast<std::uint32_t>(levels);
    res.res_width = res.full_width;
    res.res_height = res.full_height;

    const std::uint64_t top_bytes = dxgi_image_bytes(body.dxgi_format, res.full_width,
                                                     res.full_height);
    // The DDS size hint: a PITCH (one row) for a 1x1-block format, a LINEAR SIZE (the whole top
    // level) for a block-compressed one. `texture_encoder_tests` checks this rule against every
    // shipped asset rather than taking the DDS documentation's word for it.
    const bool block_compressed = bw > 1 || bh > 1;
    const std::uint32_t size_hint =
        block_compressed ? static_cast<std::uint32_t>(top_bytes)
                         : static_cast<std::uint32_t>(static_cast<std::uint64_t>(res.full_width)
                                                      * bpb);

    TextureDdsHeader& dds = res.dds;
    dds.size = 124;
    dds.flags = kDdsdCaps | kDdsdHeight | kDdsdWidth | kDdsdPixelFormat | kDdsdMipMapCount
                | (block_compressed ? kDdsdLinearSize : kDdsdPitch);
    dds.height = res.full_height;
    dds.width = res.full_width;
    dds.pitch_or_linear = size_hint;
    // Measured: 1 on every shipped 2-D texture, not 0.
    dds.depth = 1;
    dds.mip_count = static_cast<std::uint32_t>(levels);
    dds.pf_size = 32;
    dds.pf_flags = kDdpfFourCC;
    dds.fourcc[0] = 'D';
    dds.fourcc[1] = 'X';
    dds.fourcc[2] = '1';
    dds.fourcc[3] = '0';
    dds.caps = kDdsCapsTexture | (levels > 1 ? (kDdsCapsMipMap | kDdsCapsComplex) : 0u);
    dds.dxgi_format = body.dxgi_format;
    dds.dimension = kDimensionTexture2D;
    dds.misc_flag = 0;
    dds.array_size = 1;
    dds.misc_flags2 = 0;

    // ★ THE PAYLOAD IS LARGEST FIRST. `mips` is smallest-first, so this walks it backwards.
    res.payload.assign(TextureDdsHeader::kBytes, 0);
    res.images.clear();
    for (std::size_t i = 0; i < levels; ++i) {
        const model::TextureMip& m = body.mips[levels - 1 - i];
        TextureImage image;
        image.slice = 0;
        image.level = static_cast<std::uint32_t>(i);
        image.width = m.width;
        image.height = m.height;
        image.depth = 1;
        image.offset = res.payload.size();
        image.bytes = m.blocks.size();
        res.images.push_back(image);
        res.payload.insert(res.payload.end(), m.blocks.begin(), m.blocks.end());
    }
    res.payload_size = static_cast<std::uint32_t>(res.payload.size());
    res.linear_size = size_hint;
    res.reserved212 = 0;
    res.rec252 = 0;
    return Result<TextureResource>(std::move(res));
}

}  // namespace echo::codecs
