#include <echo/codecs/decal_resource.hpp>

#include <codec_bytes/byte_reader.hpp>
#include <codec_bytes/rad_table.hpp>

#include <algorithm>
#include <cstring>
#include <string>
#include <utility>

namespace echo::codecs {

namespace {

constexpr std::size_t kDescBytes = 56;

Result<DecalResource> refuse(std::string code, std::string message) {
    Diagnostic d;
    d.severity = Severity::Blocking;
    d.code = std::move(code);
    d.message = std::move(message);
    d.subject = "CDecalCRWin10";
    return Result<DecalResource>(std::vector<Diagnostic>{std::move(d)});
}

f32 saturate(f32 v) { return std::min(std::max(v, 0.0f), 1.0f); }

u8 unorm8(f32 v) { return static_cast<u8>(static_cast<int>(saturate(v) * 255.0f)); }

u16 snorm16(f32 v) {
    return static_cast<u16>(static_cast<i16>(static_cast<int>(std::min(std::max(v, -1.0f), 1.0f) * 32767.0f)));
}

void put16(SgDecal& out, std::size_t at, u16 v) { std::memcpy(out.data() + at, &v, 2); }
void put32(SgDecal& out, std::size_t at, u32 v) { std::memcpy(out.data() + at, &v, 4); }
void put_half2(SgDecal& out, std::size_t at, f32 a, f32 b) {
    put16(out, at, engine_half(a));
    put16(out, at + 2, engine_half(b));
}

}  // namespace

u16 engine_half(f32 value) {
    u32 bits = 0;
    std::memcpy(&bits, &value, 4);
    const u32 magnitude = bits & 0x7FFFFFFFu;
    const u32 rebased = magnitude >= 0x47800000u ? 0x7BFF0000u : bits * 8u + 0x40000000u;
    return magnitude >= 0x38000000u ? static_cast<u16>(((bits & 0x80000000u) | rebased) >> 16) : u16{0};
}

Result<DecalResource> decode_decal_resource(std::span<const u8> bytes) {
    if (bytes.size() < kDescBytes) return refuse("FMT.DECAL.SHORT", "shorter than the table descriptor");
    codec_bytes::ByteReader r(bytes.data(), bytes.size());
    const codec_bytes::RadTableDesc d = codec_bytes::read_desc(r);
    if (r.failed()) return refuse("FMT.DECAL.HEADER", r.error());
    if (d.count > d.capacity) return refuse("FMT.DECAL.COUNT", "count exceeds capacity");
    if (d.size != d.capacity * sizeof(DecalRow)) {
        return refuse("FMT.DECAL.STRIDE", "the table's size is not capacity * 296");
    }
    if (kDescBytes + d.count * sizeof(DecalRow) != bytes.size()) {
        return refuse("FMT.DECAL.CLOSURE", "the rows do not close at EOF: " + std::to_string(d.count) + " rows in "
                                               + std::to_string(bytes.size()) + " bytes");
    }
    DecalResource out;
    out.capacity = d.capacity;
    out.rows.resize(static_cast<std::size_t>(d.count));
    std::memcpy(out.rows.data(), bytes.data() + kDescBytes, out.rows.size() * sizeof(DecalRow));
    return Result<DecalResource>(std::move(out));
}

DecalPose decal_pose(const DecalRow& row, const Quat& rotation, const Vec3& position, const Vec3& scale) {
    DecalPose pose{rotation, position, scale};
    pose.scale.x *= row.properties.decal_scale;
    pose.scale.y *= row.properties.decal_scale;
    return pose;
}

f32 decal_view_weight(const DecalRow& row, const DecalPose& pose, f32 distance) {
    const f32 reach = row.properties.fade_distance;
    if (!(reach > 0.0f)) return 1.0f;
    const f32 full = reach * std::max(pose.scale.x, pose.scale.y);
    const f32 band = full * row.properties.fade_fraction;
    return 1.0f - saturate((distance - (full - band)) / band);
}

bool decal_submits(const DecalRow& row) { return row.properties.light_mask != 0 && row.properties.opacity > 0.0f; }

SgDecal pack_sg_decal(const DecalRow& row, const DecalPose& pose, f32 weight, const std::array<u32, 5>& texture_index) {
    const DecalProperties& p = row.properties;
    SgDecal out{};
    std::memcpy(out.data() + 0, &pose.position, 12);
    put16(out, 12, snorm16(pose.rotation.x));
    put16(out, 14, snorm16(pose.rotation.y));
    put16(out, 16, snorm16(pose.rotation.z));
    put16(out, 18, snorm16(pose.rotation.w));
    put_half2(out, 20, pose.scale.x, pose.scale.y);
    put_half2(out, 24, pose.scale.z, p.emissive_intensity);

    const f32 master = weight * p.opacity;
    out[28] = unorm8(master);
    out[29] = unorm8(master * p.albedo_opacity);
    out[30] = unorm8(master * p.normal_opacity);
    out[31] = unorm8(master * p.specular_opacity);
    out[32] = unorm8(p.emissive_color[0]);
    out[33] = unorm8(p.emissive_color[1]);
    out[34] = unorm8(p.emissive_color[2]);
    put16(out, 36, p.light_mask);
    put16(out, 38, p.flags);
    for (std::size_t k = 0; k < 4; ++k) out[40 + k] = unorm8(p.fades[k]);

    const f32 follow_x = (p.flags & 0x10u) != 0 ? pose.scale.x / p.reference_scale[0] : 1.0f;
    const f32 follow_y = (p.flags & 0x20u) != 0 ? pose.scale.y / p.reference_scale[1] : 1.0f;
    const f32 uv_x = follow_x * p.uv_scale[0];
    const f32 uv_y = follow_y * p.uv_scale[1];
    for (std::size_t k = 0; k < 5; ++k) {
        const DecalTextureTransform& t = p.textures[k];
        const std::size_t at = 48 + 16 * k;
        put32(out, at, texture_index[k]);
        put_half2(out, at + 4, t.scroll[0], t.scroll[1]);
        put_half2(out, at + 8, uv_x * t.scale[0], uv_y * t.scale[1]);
        put_half2(out, at + 12, p.uv_offset[0] + t.offset[0], p.uv_offset[1] + t.offset[1]);
    }
    return out;
}

}  // namespace echo::codecs
