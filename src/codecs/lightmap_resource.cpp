#include <echo/codecs/lightmap_resource.hpp>

#include <codec_bytes/byte_reader.hpp>
#include <codec_bytes/byte_writer.hpp>

#include <string>

namespace echo::codecs {
namespace {

Result<LightMapResource> refuse(std::string code, std::string message) {
    Diagnostic d;
    d.severity = Severity::Blocking;
    d.code = std::move(code);
    d.message = std::move(message);
    d.subject = "CGLightMapResourceWin10";
    return Result<LightMapResource>(std::vector<Diagnostic>{std::move(d)});
}

}  // namespace

Result<LightMapResource> read_light_map_resource(std::span<const std::uint8_t> bytes) {
    constexpr std::size_t kFixed = LightMapResource::kHeaderBytes + LightMapResource::kTailBytes;
    if (bytes.size() < kFixed) {
        return refuse("LIGHTMAP.SHORT", "CGLightMapData is at least 28 bytes; this blob is "
                                            + std::to_string(bytes.size()));
    }
    codec_bytes::ByteReader r(bytes.data(), bytes.size());
    const std::uint32_t bindings = r.read<std::uint32_t>();
    if (bindings != 0) {
        return refuse("LIGHTMAP.BINDINGS",
                      "meshinstancebindings count is " + std::to_string(bindings)
                          + "; its element layout has no test vector in the corpus");
    }
    LightMapResource out;
    r.read<std::uint32_t>();
    const std::uint64_t page_count = r.read<std::uint32_t>();
    const std::uint64_t expected = kFixed + LightMapResource::kPageBytes * page_count;
    if (bytes.size() != expected) {
        return refuse("LIGHTMAP.SIZE", "page count " + std::to_string(page_count) + " implies "
                                           + std::to_string(expected) + " bytes; the blob is "
                                           + std::to_string(bytes.size()));
    }
    out.pages.resize(static_cast<std::size_t>(page_count));
    for (auto& page : out.pages) {
        for (std::uint64_t& id : page) id = r.read<std::uint64_t>();
    }
    out.gpu_data_size = r.read<std::uint64_t>();
    out.element_size = r.read<std::uint32_t>();
    out.light_uv_count = r.read<std::uint32_t>();
    return Result<LightMapResource>(std::move(out));
}

std::vector<std::uint8_t> encode_light_map_resource(const LightMapResource& lm) {
    codec_bytes::ByteWriter w;
    w.u32(0);
    w.u32(0);
    w.u32(static_cast<std::uint32_t>(lm.pages.size()));
    for (const auto& page : lm.pages) {
        for (std::uint64_t id : page) w.u64(id);
    }
    w.u64(lm.gpu_data_size);
    w.u32(lm.element_size);
    w.u32(lm.light_uv_count);
    return w.take();
}

}  // namespace echo::codecs
