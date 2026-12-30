// cgtextureresourceWin10 -- CGTextureResource.  See texture_resource.hpp for the derivation and
// our notes for the evidence behind every constant here.

#include <echo/codecs/texture_resource.hpp>

#include <algorithm>
#include <cstring>

namespace echo::codecs {
namespace {

std::uint32_t rd32(const std::uint8_t* p) noexcept {
    return static_cast<std::uint32_t>(p[0]) | (static_cast<std::uint32_t>(p[1]) << 8) |
           (static_cast<std::uint32_t>(p[2]) << 16) | (static_cast<std::uint32_t>(p[3]) << 24);
}

std::int64_t rd64(const std::uint8_t* p) noexcept {
    std::uint64_t v = 0;
    for (int i = 7; i >= 0; --i) v = (v << 8) | p[static_cast<std::size_t>(i)];
    return static_cast<std::int64_t>(v);
}

void wr32(std::vector<std::uint8_t>& o, std::uint32_t v) {
    o.push_back(static_cast<std::uint8_t>(v & 0xFFu));
    o.push_back(static_cast<std::uint8_t>((v >> 8) & 0xFFu));
    o.push_back(static_cast<std::uint8_t>((v >> 16) & 0xFFu));
    o.push_back(static_cast<std::uint8_t>((v >> 24) & 0xFFu));
}

void wr64(std::vector<std::uint8_t>& o, std::int64_t s) {
    const std::uint64_t v = static_cast<std::uint64_t>(s);
    for (int i = 0; i < 8; ++i) o.push_back(static_cast<std::uint8_t>((v >> (8 * i)) & 0xFFu));
}

struct Footprint {
    std::uint32_t fmt, bw, bh, bpb;
};

// MEASURED, not assumed: recon/texture_layouts/tex_fmt2.py fits (block_w, block_h,
// bytes_per_block) against the engine's own baked per-mip byte counts and against every payload
// total, over all 12,275 assets.  Each of these 14 rows is the UNIQUE solution.
constexpr Footprint kFootprints[] = {
    {10, 1, 1, 8},    // R16G16B16A16_FLOAT      7 assets
    {26, 1, 1, 4},    // R11G11B10_FLOAT       515
    {61, 1, 1, 1},    // R8_UNORM               91
    {71, 4, 4, 8},    // BC1_UNORM            2562
    {72, 4, 4, 8},    // BC1_UNORM_SRGB       1734
    {77, 4, 4, 16},   // BC3_UNORM            2509
    {78, 4, 4, 16},   // BC3_UNORM_SRGB       1027
    {80, 4, 4, 8},    // BC4_UNORM             274
    {83, 4, 4, 16},   // BC5_UNORM            1450
    {87, 1, 1, 4},    // B8G8R8A8_UNORM          7
    {91, 1, 1, 4},    // B8G8R8A8_UNORM_SRGB     3
    {95, 4, 4, 16},   // BC6H_UF16             518
    {98, 4, 4, 16},   // BC7_UNORM             956
    {99, 4, 4, 16},   // BC7_UNORM_SRGB        622
};

}  // namespace

// The complete set of _SRGB variants in the DXGI_FORMAT enum.  Four of them ship (72, 78, 91, 99)
// and the header's own +220 flag agrees with this predicate on 12,275/12,275 assets.
bool dxgi_format_is_srgb(std::uint32_t f) noexcept {
    return f == 29u || f == 72u || f == 75u || f == 78u || f == 91u || f == 93u || f == 99u;
}

bool dxgi_format_footprint(std::uint32_t f, std::uint32_t& bw, std::uint32_t& bh,
                           std::uint32_t& bpb) noexcept {
    for (const Footprint& e : kFootprints) {
        if (e.fmt == f) {
            bw = e.bw;
            bh = e.bh;
            bpb = e.bpb;
            return true;
        }
    }
    return false;
}

std::uint64_t dxgi_image_bytes(std::uint32_t f, std::uint32_t w, std::uint32_t h) noexcept {
    std::uint32_t bw = 0, bh = 0, bpb = 0;
    if (!dxgi_format_footprint(f, bw, bh, bpb)) return 0;
    const std::uint64_t cols = (static_cast<std::uint64_t>(w) + bw - 1) / bw;
    const std::uint64_t rows = (static_cast<std::uint64_t>(h) + bh - 1) / bh;
    return cols * rows * bpb;
}

const std::uint8_t* TextureResource::image_data(std::size_t i) const noexcept {
    if (i >= images.size()) return nullptr;
    if (images[i].offset + images[i].bytes > payload.size()) return nullptr;
    return payload.data() + images[i].offset;
}

std::uint32_t TextureResource::slot_for_level(std::uint32_t level) const noexcept {
    if (level >= total_mips) return kMaxMips;
    return total_mips - 1u - level;
}

bool TextureResource::level_is_streamed(std::uint32_t level) const noexcept {
    const std::uint32_t s = slot_for_level(level);
    return s < kMaxMips && s >= res_mips;
}

bool TextureResource::streamed_asset_for_level(std::uint32_t level, std::uint64_t& asset_id,
                                               std::uint32_t& asset_bytes) const noexcept {
    asset_id = 0;
    asset_bytes = 0;
    if (!level_is_streamed(level)) return false;
    const std::uint32_t s = slot_for_level(level);
    // The sentinel test, the only correct way.  `>= 0` would drop 8,535 of the corpus's 17,226
    // real ids; see the note on streamed_mip_asset in the header.
    if (streamed_mip_asset[s] == -1) return false;
    asset_id = static_cast<std::uint64_t>(streamed_mip_asset[s]);
    asset_bytes = mip_size[s];
    return true;
}

bool TextureReader::decode(const std::vector<std::uint8_t>& resource,
                           const std::vector<std::uint8_t>& gpu, std::string& error) {
    res_ = TextureResource{};
    closed_ = false;
    error.clear();
    constexpr std::uint32_t kHead = TextureResource::kHeaderBytes;
    constexpr std::uint32_t kRec = TextureResource::kStreamRecBytes;
    if (resource.size() < static_cast<std::size_t>(kHead) + kRec) {
        error = "resource file is shorter than the 232-byte header plus its 24-byte record";
        return false;
    }
    const std::uint8_t* b = resource.data();
    for (std::uint32_t i = 0; i < TextureResource::kMaxMips; ++i) {
        res_.streamed_mip_asset[i] = rd64(b + 8u * i);
        res_.mip_size[i] = rd32(b + 128u + 4u * i);
    }
    res_.gpu_stream = rd32(b + 192);
    res_.full_width = rd32(b + 196);
    res_.full_height = rd32(b + 200);
    res_.total_mips = rd32(b + 204);
    res_.array_size = rd32(b + 208);
    res_.reserved212 = rd32(b + 212);
    res_.dxgi_format = rd32(b + 216);
    res_.is_srgb = rd32(b + 220);
    res_.is_array = rd32(b + 224);
    res_.is_volume = rd32(b + 228);
    res_.res_width = rd32(b + 232);
    res_.res_height = rd32(b + 236);
    res_.res_mips = rd32(b + 240);
    res_.payload_size = rd32(b + 244);
    res_.linear_size = rd32(b + 248);
    res_.rec252 = rd32(b + 252);

    // Where the payload is.  data[+192] decides; CGTextureResource::Attach branches on exactly this
    // word.
    if (res_.gpu_stream != 0) {
        if (resource.size() != static_cast<std::size_t>(kHead) + kRec) {
            error = "GPU-stream-backed texture has trailing bytes in the resource file";
            return false;
        }
        res_.payload = gpu;
    } else {
        if (gpu.size() != 16u ||
            std::any_of(gpu.begin(), gpu.end(), [](std::uint8_t v) { return v != 0; })) {
            error = "inline texture must carry a 16-byte all-zero GPU stream";
            return false;
        }
        if (resource.size() < TextureResource::kPayloadStart) {
            error = "inline texture is shorter than its payload start";
            return false;
        }
        res_.payload.assign(resource.begin() + TextureResource::kPayloadStart, resource.end());
    }
    if (res_.payload.size() != res_.payload_size) {
        error = "payload length does not match the size the header states";
        return false;
    }
    if (res_.payload.size() < TextureDdsHeader::kBytes ||
        std::memcmp(res_.payload.data(), "DDS ", 4) != 0) {
        error = "payload is not a DDS file";
        return false;
    }
    const std::uint8_t* d = res_.payload.data();
    TextureDdsHeader& h = res_.dds;
    h.size = rd32(d + 4);
    h.flags = rd32(d + 8);
    h.height = rd32(d + 12);
    h.width = rd32(d + 16);
    h.pitch_or_linear = rd32(d + 20);
    h.depth = rd32(d + 24);
    h.mip_count = rd32(d + 28);
    for (std::uint32_t i = 0; i < 11; ++i) h.reserved1[i] = rd32(d + 32 + 4 * i);
    h.pf_size = rd32(d + 76);
    h.pf_flags = rd32(d + 80);
    std::memcpy(h.fourcc, d + 84, 4);
    h.rgb_bit_count = rd32(d + 88);
    h.r_mask = rd32(d + 92);
    h.g_mask = rd32(d + 96);
    h.b_mask = rd32(d + 100);
    h.a_mask = rd32(d + 104);
    h.caps = rd32(d + 108);
    h.caps2 = rd32(d + 112);
    h.caps3 = rd32(d + 116);
    h.caps4 = rd32(d + 120);
    h.reserved2 = rd32(d + 124);
    if (h.size != 124u || h.pf_size != 32u || (h.pf_flags & 4u) == 0u ||
        std::memcmp(h.fourcc, "DX10", 4) != 0) {
        error = "DDS payload is not DX10-extended";
        return false;
    }
    h.dxgi_format = rd32(d + 128);
    h.dimension = rd32(d + 132);
    h.misc_flag = rd32(d + 136);
    h.array_size = rd32(d + 140);
    h.misc_flags2 = rd32(d + 144);

    // The image split.  Every length below is COMPUTED from the DXGI format; nothing is copied.
    // Volume textures are one slice whose depth halves per level; array textures are `array_size`
    // slices of a 2-D chain.  Both rules are killed by ablation on the corpus (A22b: 688 files,
    // A23b: 109 files) and neither is folded into the other.
    const std::uint32_t slices = h.is_volume() ? 1u : h.array_size;
    std::uint64_t off = TextureDdsHeader::kBytes;
    res_.images.clear();
    for (std::uint32_t s = 0; s < slices; ++s) {
        for (std::uint32_t lvl = 0; lvl < h.mip_count; ++lvl) {
            TextureImage im;
            im.slice = s;
            im.level = lvl;
            im.width = std::max(1u, h.width >> lvl);
            im.height = std::max(1u, h.height >> lvl);
            im.depth = h.is_volume() ? std::max(1u, h.depth >> lvl) : 1u;
            const std::uint64_t one = dxgi_image_bytes(h.dxgi_format, im.width, im.height);
            if (one == 0) {
                error = "no measured footprint for this DXGI format";
                return false;
            }
            im.bytes = one * im.depth;
            im.offset = off;
            if (off + im.bytes > res_.payload.size()) {
                error = "an image runs past the end of the payload";
                return false;
            }
            off += im.bytes;
            res_.images.push_back(im);
        }
    }
    if (off != res_.payload.size()) {
        error = "CLOSURE: the computed image split does not consume the payload exactly";
        return false;
    }
    closed_ = true;
    return true;
}

// The ONE writer. `TextureReader::encode` below forwards to it, so a decoded resource and an
// AUTHORED one travel the same code -- which is the property that stops a second encoder existing
// and drifting. The body was MOVED here, not copied.
bool author_texture(const TextureResource& r, std::vector<std::uint8_t>& resource,
                    std::vector<std::uint8_t>& gpu, std::string& error) {
    error.clear();
    resource.clear();
    gpu.clear();

    // The payload, rebuilt: the DDS header from the decoded fields, then every image at the offset
    // the format says it belongs at.
    std::vector<std::uint8_t> pay;
    pay.reserve(r.payload.size());
    pay.insert(pay.end(), {'D', 'D', 'S', ' '});
    const TextureDdsHeader& h = r.dds;
    wr32(pay, h.size);
    wr32(pay, h.flags);
    wr32(pay, h.height);
    wr32(pay, h.width);
    wr32(pay, h.pitch_or_linear);
    wr32(pay, h.depth);
    wr32(pay, h.mip_count);
    for (std::uint32_t v : h.reserved1) wr32(pay, v);
    wr32(pay, h.pf_size);
    wr32(pay, h.pf_flags);
    pay.insert(pay.end(), h.fourcc, h.fourcc + 4);
    wr32(pay, h.rgb_bit_count);
    wr32(pay, h.r_mask);
    wr32(pay, h.g_mask);
    wr32(pay, h.b_mask);
    wr32(pay, h.a_mask);
    wr32(pay, h.caps);
    wr32(pay, h.caps2);
    wr32(pay, h.caps3);
    wr32(pay, h.caps4);
    wr32(pay, h.reserved2);
    wr32(pay, h.dxgi_format);
    wr32(pay, h.dimension);
    wr32(pay, h.misc_flag);
    wr32(pay, h.array_size);
    wr32(pay, h.misc_flags2);
    if (pay.size() != TextureDdsHeader::kBytes) {
        error = "internal: DDS header did not re-emit at 148 bytes";
        return false;
    }
    for (const TextureImage& im : r.images) {
        const std::uint64_t one = dxgi_image_bytes(h.dxgi_format, im.width, im.height);
        if (one * im.depth != im.bytes) {
            error = "an image length disagrees with the format's computed footprint";
            return false;
        }
        if (im.offset + im.bytes > r.payload.size()) {
            error = "an image runs past the end of the payload";
            return false;
        }
        pay.insert(pay.end(), r.payload.begin() + static_cast<std::ptrdiff_t>(im.offset),
                   r.payload.begin() + static_cast<std::ptrdiff_t>(im.offset + im.bytes));
    }

    resource.reserve(TextureResource::kPayloadStart + (r.gpu_stream ? 0 : pay.size()));
    for (std::int64_t v : r.streamed_mip_asset) wr64(resource, v);
    for (std::uint32_t v : r.mip_size) wr32(resource, v);
    wr32(resource, r.gpu_stream);
    wr32(resource, r.full_width);
    wr32(resource, r.full_height);
    wr32(resource, r.total_mips);
    wr32(resource, r.array_size);
    wr32(resource, r.reserved212);
    wr32(resource, r.dxgi_format);
    wr32(resource, r.is_srgb);
    wr32(resource, r.is_array);
    wr32(resource, r.is_volume);
    wr32(resource, r.res_width);
    wr32(resource, r.res_height);
    wr32(resource, r.res_mips);
    wr32(resource, static_cast<std::uint32_t>(pay.size()));
    wr32(resource, r.linear_size);
    wr32(resource, r.rec252);
    if (resource.size() != TextureResource::kPayloadStart) {
        error = "internal: header did not re-emit at 256 bytes";
        return false;
    }
    if (r.gpu_stream != 0) {
        gpu = std::move(pay);
    } else {
        gpu.assign(16u, 0u);
        resource.insert(resource.end(), pay.begin(), pay.end());
    }
    return true;
}

bool TextureReader::encode(std::vector<std::uint8_t>& resource, std::vector<std::uint8_t>& gpu,
                           std::string& error) const {
    return author_texture(res_, resource, gpu, error);
}

}  // namespace echo::codecs
