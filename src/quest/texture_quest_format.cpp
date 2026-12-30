#include <echo/quest/texture_quest_format.hpp>

#include <algorithm>
#include <cstring>
#include <limits>

namespace echo::quest {
namespace {

constexpr QuestFormatRule kFormatRules[] = {
    {71, 87, 8, 8, 16, "BC1_UNORM -> ASTC_8x8"},
    {72, 88, 8, 8, 16, "BC1_UNORM_SRGB -> ASTC_8x8_SRGB"},
    {77, 87, 8, 8, 16, "BC3_UNORM -> ASTC_8x8"},
    {78, 88, 8, 8, 16, "BC3_UNORM_SRGB -> ASTC_8x8_SRGB"},
    {80, 87, 8, 8, 16, "BC4_UNORM -> ASTC_8x8"},
    {83, 87, 8, 8, 16, "BC5_UNORM -> ASTC_8x8"},
    {95, 87, 8, 8, 16, "BC6H_UF16 -> ASTC_8x8"},
    {91, 88, 8, 8, 16, "B8G8R8A8_UNORM_SRGB -> ASTC_8x8_SRGB"},
    {98, 73, 4, 4, 16, "BC7_UNORM -> ASTC_4x4"},
    {99, 74, 4, 4, 16, "BC7_UNORM_SRGB -> ASTC_4x4_SRGB"},
    {61, 0, 1, 1, 1, "R8_UNORM -> raw R8"},
    {87, 14, 1, 1, 4, "B8G8R8A8_UNORM -> raw RGBA8"},
};

Diagnostic refusal(const char* code, std::string message) {
    Diagnostic d;
    d.severity = Severity::Blocking;
    d.code = code;
    d.message = std::move(message);
    d.subject = "CGTextureResourceAndroid";
    return d;
}

template <class T>
Result<T> refused(const char* code, std::string message) {
    return Result<T>(std::vector<Diagnostic>{refusal(code, std::move(message))});
}

template <class T>
void put(std::vector<std::uint8_t>& out, const T& v) {
    const auto* p = reinterpret_cast<const std::uint8_t*>(&v);
    out.insert(out.end(), p, p + sizeof(T));
}

std::uint64_t image_bytes(const QuestFormatRule& f, std::uint32_t w, std::uint32_t h) {
    const std::uint64_t bx = (std::max(w, 1u) + f.block_w - 1) / f.block_w;
    const std::uint64_t by = (std::max(h, 1u) + f.block_h - 1) / f.block_h;
    return bx * by * f.bytes_per_block;
}

std::uint32_t align_up(std::uint32_t v, std::uint32_t a) { return (v + a - 1) / a * a; }

}  // namespace

std::span<const QuestFormatRule> quest_format_rules() { return kFormatRules; }

Result<QuestTexture> transform_texture(const codecs::TextureResource& pc, const QuestTextureRules& rules) {
    const std::span<const QuestFormatRule> table =
        rules.formats.empty() ? quest_format_rules() : std::span<const QuestFormatRule>(rules.formats);
    const auto rule = std::find_if(table.begin(), table.end(),
                                   [&](const QuestFormatRule& f) { return f.pc_dxgi == pc.dxgi_format; });
    if (rule == table.end())
        return refused<QuestTexture>("QUEST.TEXTURE.FORMAT_UNMAPPED",
                                     "no Quest format for PC DXGI format " + std::to_string(pc.dxgi_format));
    std::uint32_t pc_bw = 0, pc_bh = 0, pc_bpb = 0;
    if (!codecs::dxgi_format_footprint(pc.dxgi_format, pc_bw, pc_bh, pc_bpb))
        return refused<QuestTexture>("QUEST.TEXTURE.FORMAT_UNMAPPED",
                                     "PC DXGI format " + std::to_string(pc.dxgi_format) + " has no footprint");
    const QuestFormatRule pc_rule{pc.dxgi_format, pc.dxgi_format, pc_bw, pc_bh, pc_bpb, "PC"};
    if (pc.total_mips == 0 || pc.total_mips > codecs::TextureResource::kMaxMips || pc.res_mips > pc.total_mips)
        return refused<QuestTexture>("QUEST.TEXTURE.SIZE", "mip counts out of range");

    const bool align = rules.block_aligned_dims;
    const std::uint32_t full_w = align ? align_up(pc.full_width, rule->block_w) : pc.full_width;
    const std::uint32_t full_h = align ? align_up(pc.full_height, rule->block_h) : pc.full_height;
    const std::uint32_t res_w = align ? align_up(pc.res_width, rule->block_w) : pc.res_width;
    const std::uint32_t res_h = align ? align_up(pc.res_height, rule->block_h) : pc.res_height;

    // A slot's PC size covers every slice and depth layer of that level, so the Quest size is the
    // Quest image size times the same multiple.
    std::uint32_t mip_size[codecs::TextureResource::kMaxMips];
    std::fill(std::begin(mip_size), std::end(mip_size), 0xFFFFFFFFu);
    for (std::uint32_t slot = 0; slot < pc.total_mips; ++slot) {
        // A fully resident texture states no level sizes; Quest keeps the sentinel.
        if (pc.mip_size[slot] == 0xFFFFFFFFu) continue;
        const std::uint32_t shift = pc.total_mips - 1 - slot;
        const std::uint32_t pw = std::max(1u, pc.full_width >> shift), ph = std::max(1u, pc.full_height >> shift);
        const std::uint64_t pc_one = image_bytes(pc_rule, pw, ph);
        if (pc_one == 0 || pc.mip_size[slot] % pc_one != 0)
            return refused<QuestTexture>("QUEST.TEXTURE.SIZE",
                                         "slot " + std::to_string(slot) + " is not a whole number of images");
        const std::uint64_t layers = pc.mip_size[slot] / pc_one;
        const std::uint64_t q = layers * image_bytes(*rule, std::max(1u, full_w >> shift), std::max(1u, full_h >> shift));
        if (q > std::numeric_limits<std::uint32_t>::max())
            return refused<QuestTexture>("QUEST.TEXTURE.TOO_BIG", "slot " + std::to_string(slot) + " exceeds 4 GiB");
        mip_size[slot] = rules.quest_mip_sizes ? static_cast<std::uint32_t>(q) : pc.mip_size[slot];
    }

    QuestTexture out;
    out.payload_in_gpu_stream = pc.gpu_stream != 0;
    for (const codecs::TextureImage& img : pc.images) {
        const std::uint64_t bytes = image_bytes(*rule, img.width, img.height) * std::max(1u, img.depth);
        out.resident.push_back({out.payload_bytes, bytes});
        out.payload_bytes += bytes;
    }
    for (std::uint32_t slot = pc.res_mips; slot < pc.total_mips; ++slot) {
        if (pc.streamed_mip_asset[slot] == -1) continue;
        out.streamed.push_back({slot, static_cast<std::uint64_t>(pc.streamed_mip_asset[slot]), mip_size[slot]});
    }
    if (out.payload_bytes > std::numeric_limits<std::uint32_t>::max())
        return refused<QuestTexture>("QUEST.TEXTURE.TOO_BIG", "the resident payload exceeds 4 GiB");

    std::vector<std::uint8_t>& h = out.header;
    h.reserve(codecs::TextureResource::kPayloadStart);
    for (const std::int64_t id : pc.streamed_mip_asset) put(h, id);
    for (const std::uint32_t s : mip_size) put(h, s);
    put(h, pc.gpu_stream);
    put(h, full_w);
    put(h, full_h);
    put(h, pc.total_mips);
    put(h, pc.array_size);
    put(h, pc.reserved212);
    put(h, rules.format_word ? rule->quest_format : pc.dxgi_format);
    put(h, pc.is_srgb);
    put(h, pc.is_array);
    put(h, pc.is_volume);
    put(h, res_w);
    put(h, res_h);
    put(h, pc.res_mips);
    put(h, rules.raw_payload_size ? static_cast<std::uint32_t>(out.payload_bytes) : pc.payload_size);
    if (!rules.short_record) {
        put(h, pc.linear_size);
        put(h, pc.rec252);
    }
    return out;
}

Result<std::vector<std::span<const std::uint8_t>>> slice_quest_payload(const QuestTexture& qt,
                                                                      std::span<const std::uint8_t> payload) {
    using Slices = std::vector<std::span<const std::uint8_t>>;
    if (qt.payload_bytes != payload.size())
        return refused<Slices>("QUEST.TEXTURE.EXTENTS", "the extents cover " + std::to_string(qt.payload_bytes) +
                                                            " bytes of a " + std::to_string(payload.size()) +
                                                            "-byte payload");
    Slices slices;
    for (const QuestImageExtent& e : qt.resident) slices.push_back(payload.subspan(e.offset, e.bytes));
    return slices;
}

Result<QuestTextureFiles> write_quest_texture(const QuestTexture& qt,
                                              std::span<const std::span<const std::uint8_t>> images) {
    if (images.size() != qt.resident.size())
        return refused<QuestTextureFiles>("QUEST.TEXTURE.EXTENTS", "image count differs from the resident images");
    QuestTextureFiles files;
    std::vector<std::uint8_t>& payload = qt.payload_in_gpu_stream ? files.gpu : files.resource;
    files.resource = qt.header;
    payload.reserve(payload.size() + qt.payload_bytes);
    for (std::size_t i = 0; i < images.size(); ++i) {
        if (images[i].size() != qt.resident[i].bytes)
            return refused<QuestTextureFiles>("QUEST.TEXTURE.EXTENTS",
                                              "image " + std::to_string(i) + " is " + std::to_string(images[i].size()) +
                                                  " bytes, its extent " + std::to_string(qt.resident[i].bytes));
        payload.insert(payload.end(), images[i].begin(), images[i].end());
    }
    if (!qt.payload_in_gpu_stream) files.gpu.assign(kQuestTextureStubBytes, 0);
    return files;
}

Result<std::vector<std::uint8_t>> write_quest_packfile(const QuestStreamedLevel& level,
                                                       std::span<const std::uint8_t> blocks) {
    if (blocks.size() != level.bytes)
        return refused<std::vector<std::uint8_t>>("QUEST.TEXTURE.PACKFILE",
                                                  "slot " + std::to_string(level.slot) + " is " +
                                                      std::to_string(level.bytes) + " bytes, given " +
                                                      std::to_string(blocks.size()));
    return std::vector<std::uint8_t>(blocks.begin(), blocks.end());
}

}  // namespace echo::quest
