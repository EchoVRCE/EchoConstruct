#include <echo/codecs/json_resource.hpp>

#include <algorithm>
#include <cstring>

namespace echo::codecs {
namespace {

constexpr std::size_t kPathCapacity = kJsonResourceHeaderSize - kJsonResourcePathOffset;

Diagnostic layout_error(std::string message) {
    return {Severity::Blocking, "CODEC.JSON.LAYOUT", "A CJsonResource file " + std::move(message), {}, {}};
}

u64 read_u64(std::span<const u8> bytes, std::size_t at) {
    u64 v = 0;
    std::memcpy(&v, bytes.data() + at, sizeof v);
    return v;
}

bool all_zero(std::span<const u8> bytes) {
    return std::all_of(bytes.begin(), bytes.end(), [](u8 b) { return b == 0; });
}

}  // namespace

Result<JsonResource> decode_json_resource(std::span<const u8> bytes) {
    if (bytes.size() < kJsonResourceHeaderSize) return std::vector{layout_error("is shorter than its 0x220-byte header.")};
    if (read_u64(bytes, 0) != 0 || !all_zero(bytes.subspan(0x10, 0x10))) {
        return std::vector{layout_error("has non-zero bytes where its header holds zeros.")};
    }
    if (read_u64(bytes, 8) != bytes.size() - kJsonResourceHeaderSize) {
        return std::vector{layout_error("states a body length that is not the bytes after its header.")};
    }
    const std::span<const u8> path_field = bytes.subspan(kJsonResourcePathOffset, kPathCapacity);
    const auto nul = std::find(path_field.begin(), path_field.end(), u8{0});
    if (nul == path_field.end() || !all_zero({nul, path_field.end()})) {
        return std::vector{layout_error("has a source path that is not NUL-terminated and zero-padded.")};
    }
    JsonResource out;
    out.source_path.assign(path_field.begin(), nul);
    out.body.assign(bytes.begin() + kJsonResourceHeaderSize, bytes.end());
    return out;
}

Result<std::vector<u8>> encode_json_resource(const JsonResource& resource) {
    if (resource.source_path.size() >= kPathCapacity || resource.source_path.find('\0') != std::string::npos) {
        return std::vector{layout_error("source path must be shorter than 512 bytes and hold no NUL: " + resource.source_path)};
    }
    std::vector<u8> out(kJsonResourceHeaderSize + resource.body.size(), u8{0});
    const u64 body_length = resource.body.size();
    std::memcpy(out.data() + 8, &body_length, sizeof body_length);
    std::memcpy(out.data() + kJsonResourcePathOffset, resource.source_path.data(), resource.source_path.size());
    std::memcpy(out.data() + kJsonResourceHeaderSize, resource.body.data(), resource.body.size());
    return out;
}

}  // namespace echo::codecs
