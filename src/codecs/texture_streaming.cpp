#include <echo/codecs/texture_streaming.hpp>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <string>

namespace echo::codecs {
namespace {

Result<TextureStreamingResource> refuse(std::string message) {
    Diagnostic d;
    d.severity = Severity::Blocking;
    d.code = "TEXSTREAM.DECODE";
    d.message = std::move(message);
    d.subject = "CGTextureStreamingResourceWin10";
    return Result<TextureStreamingResource>(std::vector<Diagnostic>{std::move(d)});
}

class Cursor {
public:
    explicit Cursor(std::span<const std::uint8_t> b) : b_(b) {}
    bool take(void* out, std::size_t n) {
        if (b_.size() - at_ < n) return false;
        std::memcpy(out, b_.data() + at_, n);
        at_ += n;
        return true;
    }
    bool count(std::uint32_t& n, std::size_t elem) {
        return take(&n, 4) && static_cast<std::uint64_t>(n) * elem <= b_.size() - at_;
    }
    std::span<const std::uint8_t> rest() const { return b_.subspan(at_); }
    std::size_t at() const { return at_; }

private:
    std::span<const std::uint8_t> b_;
    std::size_t at_ = 0;
};

template <class T>
void put(std::vector<std::uint8_t>& out, const T& v) {
    const auto* p = reinterpret_cast<const std::uint8_t*>(&v);
    out.insert(out.end(), p, p + sizeof(T));
}

}  // namespace

Result<TextureStreamingResource> decode_texture_streaming(std::span<const std::uint8_t> bytes) {
    TextureStreamingResource r;
    Cursor c(bytes);
    std::uint32_t n = 0;
    if (!c.take(&r.header, 8)) return refuse("shorter than its 8-byte header");
    if (!c.count(n, 8)) return refuse("texture table runs past the end");
    r.textures.resize(n);
    c.take(r.textures.data(), 8u * n);
    if (!c.count(n, kTextureStreamingSectorRecord)) return refuse("sector table runs past the end");
    r.sector_records.resize(kTextureStreamingSectorRecord * n);
    c.take(r.sector_records.data(), r.sector_records.size());
    if (!c.count(n, 8)) return refuse("scale table runs past the end at " + std::to_string(c.at()));
    r.scales.resize(n);
    for (TextureStreamingScale& s : r.scales) {
        c.take(&s.texture, 4);
        c.take(&s.scale, 4);
    }
    const std::span<const std::uint8_t> tail = c.rest();
    if (tail.size() < 8) return refuse("no room for the two spatial table counts");
    r.spatial_tail.assign(tail.begin(), tail.end());
    return Result<TextureStreamingResource>(std::move(r));
}

std::vector<std::uint8_t> encode_texture_streaming(const TextureStreamingResource& r) {
    std::vector<std::uint8_t> out;
    out.reserve(8 + 4 + 8 * r.textures.size() + 4 + r.sector_records.size() + 4 + 8 * r.scales.size()
                + r.spatial_tail.size());
    put(out, r.header);
    put(out, static_cast<std::uint32_t>(r.textures.size()));
    for (std::uint64_t t : r.textures) put(out, t);
    put(out, static_cast<std::uint32_t>(r.sector_records.size() / kTextureStreamingSectorRecord));
    out.insert(out.end(), r.sector_records.begin(), r.sector_records.end());
    put(out, static_cast<std::uint32_t>(r.scales.size()));
    for (const TextureStreamingScale& s : r.scales) {
        put(out, s.texture);
        put(out, s.scale);
    }
    out.insert(out.end(), r.spatial_tail.begin(), r.spatial_tail.end());
    return out;
}

bool is_model_texture_streaming(const TextureStreamingResource& r) {
    if (r.header != kTextureStreamingHeader || !r.sector_records.empty()) return false;
    if (r.spatial_tail != std::vector<std::uint8_t>(8, 0)) return false;
    if (r.scales.size() != r.textures.size()) return false;
    for (std::size_t i = 0; i < r.scales.size(); ++i) {
        if (r.scales[i].texture != i) return false;
    }
    return true;
}

Result<std::vector<std::uint8_t>> author_model_texture_streaming(std::span<const std::uint8_t> root_list) {
    using Bytes = Result<std::vector<std::uint8_t>>;
    Result<TextureStreamingResource> list = decode_texture_streaming(root_list);
    if (!list.has_value()) return Bytes(std::vector<Diagnostic>(list.diagnostics().begin(), list.diagnostics().end()));
    if (!is_model_texture_streaming(list.value())) {
        return Bytes(std::vector<Diagnostic>{{Severity::Blocking, "TEXSTREAM.NOT_MODEL",
                                              "The game model's texture-streaming list has sector records, spatial tables or scales "
                                              "out of texture order, which a model's list never has; its copy cannot be written.",
                                              "CGTextureStreamingResourceWin10", {}}});
    }
    return Bytes(encode_texture_streaming(list.value()));
}

float max_world_per_uv_area(std::span<const float> positions_xyz, std::span<const float> uv_xy,
                            std::span<const std::uint32_t> indices) {
    // Below this a UV triangle is a sliver whose ratio says nothing about texel density.
    constexpr double kMinUvArea = 1e-12;
    double densest = 0.0;
    for (std::size_t t = 0; t + 2 < indices.size(); t += 3) {
        const std::size_t a = indices[t], b = indices[t + 1], c = indices[t + 2];
        const std::size_t top = std::max({a, b, c});
        if (3 * top + 2 >= positions_xyz.size() || 2 * top + 1 >= uv_xy.size()) continue;
        const double e1[3] = {positions_xyz[3 * b] - positions_xyz[3 * a], positions_xyz[3 * b + 1] - positions_xyz[3 * a + 1],
                              positions_xyz[3 * b + 2] - positions_xyz[3 * a + 2]};
        const double e2[3] = {positions_xyz[3 * c] - positions_xyz[3 * a], positions_xyz[3 * c + 1] - positions_xyz[3 * a + 1],
                              positions_xyz[3 * c + 2] - positions_xyz[3 * a + 2]};
        const double cx = e1[1] * e2[2] - e1[2] * e2[1];
        const double cy = e1[2] * e2[0] - e1[0] * e2[2];
        const double cz = e1[0] * e2[1] - e1[1] * e2[0];
        const double u1 = uv_xy[2 * b] - uv_xy[2 * a], v1 = uv_xy[2 * b + 1] - uv_xy[2 * a + 1];
        const double u2 = uv_xy[2 * c] - uv_xy[2 * a], v2 = uv_xy[2 * c + 1] - uv_xy[2 * a + 1];
        const double uv_area = 0.5 * std::abs(u1 * v2 - u2 * v1);
        if (uv_area <= kMinUvArea) continue;
        densest = std::max(densest, 0.5 * std::sqrt(cx * cx + cy * cy + cz * cz) / uv_area);
    }
    return static_cast<float>(densest);
}

float no_uv_area_scale(std::span<const float> positions_xyz, std::span<const std::uint32_t> indices) {
    double area = 0.0;
    for (std::size_t t = 0; t + 2 < indices.size(); t += 3) {
        const std::size_t a = indices[t], b = indices[t + 1], c = indices[t + 2];
        if (3 * std::max({a, b, c}) + 2 >= positions_xyz.size()) continue;
        const double e1[3] = {positions_xyz[3 * b] - positions_xyz[3 * a], positions_xyz[3 * b + 1] - positions_xyz[3 * a + 1],
                              positions_xyz[3 * b + 2] - positions_xyz[3 * a + 2]};
        const double e2[3] = {positions_xyz[3 * c] - positions_xyz[3 * a], positions_xyz[3 * c + 1] - positions_xyz[3 * a + 1],
                              positions_xyz[3 * c + 2] - positions_xyz[3 * a + 2]};
        const double cx = e1[1] * e2[2] - e1[2] * e2[1];
        const double cy = e1[2] * e2[0] - e1[0] * e2[2];
        const double cz = e1[0] * e2[1] - e1[1] * e2[0];
        area += 0.5 * std::sqrt(cx * cx + cy * cy + cz * cz);
    }
    const auto scale = static_cast<float>(area);
    return is_streamable_scale(scale) ? scale : 1.0f;
}

bool is_streamable_scale(float scale) { return std::isfinite(scale) && scale > 0.0f; }

TextureStreamingResource model_texture_streaming(std::span<const std::uint64_t> textures,
                                                 std::span<const float> scales) {
    TextureStreamingResource r;
    r.textures.assign(textures.begin(), textures.end());
    for (std::size_t i = 0; i < textures.size() && i < scales.size(); ++i) {
        r.scales.push_back({static_cast<std::uint32_t>(i), scales[i]});
    }
    return r;
}

}  // namespace echo::codecs
