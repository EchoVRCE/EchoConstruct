#include <echo/renderer/probe_scene.hpp>

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>

#include "internal/bake_routes.hpp"

namespace echo::render {

namespace {

u16 snorm16(f32 v) noexcept {
    const f32 clamped = std::clamp(v, -1.0f, 1.0f);
    return static_cast<u16>(static_cast<i16>(std::lround(clamped * 32767.0f)));
}

// Round to nearest even, as F32C/_mm_cvtps_ph does; the shader reads it back with legacyF16ToF32.
u16 half_bits(f32 value) noexcept {
    const u32 f = std::bit_cast<u32>(value);
    const u32 sign = (f >> 16) & 0x8000u;
    const u32 magnitude = f & 0x7FFFFFFFu;
    if (magnitude >= 0x7F800000u) return static_cast<u16>(sign | 0x7C00u | (magnitude > 0x7F800000u ? 0x200u : 0u));
    if (magnitude >= 0x477FF000u) return static_cast<u16>(sign | 0x7C00u);   // rounds past 65504
    if (magnitude < 0x38800000u) {                                           // subnormal half or zero
        const f32 scaled = std::bit_cast<f32>(magnitude) * 16777216.0f;      // 2^24: units of 2^-24
        return static_cast<u16>(sign | static_cast<u32>(std::nearbyint(scaled)));
    }
    const u32 rebiased = magnitude - (112u << 23);
    const u32 rounded = rebiased + 0xFFFu + ((rebiased >> 13) & 1u);
    return static_cast<u16>(sign | (rounded >> 13));
}

u32 pack_pair(u16 low, u16 high) noexcept { return static_cast<u32>(low) | (static_cast<u32>(high) << 16); }

// `rot` takes world to local (row-major, local_i = sum_j rot[3i + j] * world_j), so the quaternion
// the shader applies to go local -> world is that of its transpose.
Quat local_to_world(const f32 rot[9]) noexcept {
    const f32 m00 = rot[0], m01 = rot[3], m02 = rot[6];
    const f32 m10 = rot[1], m11 = rot[4], m12 = rot[7];
    const f32 m20 = rot[2], m21 = rot[5], m22 = rot[8];
    Quat q;
    const f32 trace = m00 + m11 + m22;
    if (trace > 0.0f) {
        const f32 s = std::sqrt(trace + 1.0f) * 2.0f;
        q = {(m21 - m12) / s, (m02 - m20) / s, (m10 - m01) / s, 0.25f * s};
    } else if (m00 > m11 && m00 > m22) {
        const f32 s = std::sqrt(1.0f + m00 - m11 - m22) * 2.0f;
        q = {0.25f * s, (m01 + m10) / s, (m02 + m20) / s, (m21 - m12) / s};
    } else if (m11 > m22) {
        const f32 s = std::sqrt(1.0f + m11 - m00 - m22) * 2.0f;
        q = {(m01 + m10) / s, 0.25f * s, (m12 + m21) / s, (m02 - m20) / s};
    } else {
        const f32 s = std::sqrt(1.0f + m22 - m00 - m11) * 2.0f;
        q = {(m02 + m20) / s, (m12 + m21) / s, 0.25f * s, (m10 - m01) / s};
    }
    const f32 length = std::sqrt(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w);
    return length > 0.0f ? Quat{q.x / length, q.y / length, q.z / length, q.w / length} : Quat{};
}

ProbeScene refuse(std::string why) {
    ProbeScene out;
    out.why = std::move(why);
    return out;
}

}  // namespace

ProbeGpuBox pack_probe_box(const codecs::ProbeBoundingBox& box) noexcept {
    const Quat q = local_to_world(box.rot);
    ProbeGpuBox out;
    out.words[0] = pack_pair(snorm16(q.x), snorm16(q.y));
    out.words[1] = pack_pair(snorm16(q.z), snorm16(q.w));
    out.words[2] = std::bit_cast<u32>(box.probepos.x);
    out.words[3] = std::bit_cast<u32>(box.probepos.y);
    out.words[4] = std::bit_cast<u32>(box.probepos.z);
    out.words[5] = pack_pair(half_bits(box.min.x), half_bits(box.min.y));
    out.words[6] = pack_pair(half_bits(box.min.z), half_bits(box.max.x));
    out.words[7] = pack_pair(half_bits(box.max.y), half_bits(box.max.z));
    return out;
}

ProbeScene build_probe_scene(std::span<const u8> resource, std::vector<u8> sidecar) {
    Result<codecs::ReflectionProbeResource> decoded = codecs::decode_probe_resource(resource);
    if (!decoded.ok()) {
        return refuse("the reflection-probe resource does not decode: "
                      + std::string(decoded.diagnostics().empty() ? "" : decoded.diagnostics()[0].message));
    }
    const codecs::ReflectionProbeResource& probes = decoded.value();
    const std::size_t count = probes.boundingboxes.size();
    if (count == 0) return refuse("the level ships no reflection probes; the engine binds a black cube");
    if (probes.textureformat != codecs::kProbeTextureFormatBc6hUf) {
        return refuse("the probe texture format is " + std::to_string(probes.textureformat) + ", not BC6H_UF (59)");
    }
    for (std::size_t i = 0; i < count; ++i) {
        if (probes.mipcounts[i] != kProbeCubeMips) {
            return refuse("probe " + std::to_string(i) + " has " + std::to_string(probes.mipcounts[i])
                          + " mips; the cube array holds 9");
        }
        if (probes.gpuoffsets[i] != i * codecs::kProbeCubeBytes) {
            return refuse("probe " + std::to_string(i) + "'s sidecar extent is not the 524,448-B cube layout");
        }
    }
    const std::size_t expected = count * codecs::kProbeCubeBytes;
    if (probes.gpumemsize != expected || sidecar.size() != expected) {
        return refuse("the probe sidecar holds " + std::to_string(sidecar.size()) + " B; " + std::to_string(count)
                      + " cubes need " + std::to_string(expected));
    }

    ProbeScene out;
    out.active = true;
    out.probe_count = static_cast<u32>(count);
    out.cube_texels = std::move(sidecar);
    out.points = probes.points;
    out.boxes.reserve(count);
    for (const codecs::ProbeBoundingBox& box : probes.boundingboxes) out.boxes.push_back(pack_probe_box(box));
    return out;
}

void bind_probe_placements(ProbeScene& probes, const SceneData& scene, std::span<const codecs::StockProbeWord> stock_probe) {
    probes.placement_probe.assign(scene.instances.size(), kNoProbe);
    probes.placements_with_probe = 0;
    if (!probes.active) return;
    for (std::size_t p = 0; p < scene.instances.size(); ++p) {
        const f32* world = scene.instances[p].world;
        const Vec3 origin{world[3], world[7], world[11]};
        const codecs::StockProbeWord* stock = p < stock_probe.size() && stock_probe[p].word != codecs::kNoProbeWord ? &stock_probe[p] : nullptr;
        const u16  word = codecs::static_probe_word(stock, origin, probes.points, true);
        const u32  probe = word < probes.probe_count ? u32{word} : codecs::select_probe(probes.points, origin);
        probes.placement_probe[p] = probe;
        if (probe != kNoProbe) ++probes.placements_with_probe;
    }
}

bool document_probe_look(const model::Document& doc, ProbeScene& probes, std::string& why) {
    for (const model::Resource& resource : doc.resources) {
        if (resource.kind != model::ResourceKind::PostProcessSettings) continue;
        const auto*   body = std::get_if<model::PostProcessBody>(&resource.body);
        LookConstants look;
        if (body == nullptr || !decode_look_constants(body->raw, look, why)) break;
        probes.world_ambient_spec = look.ambient.world_ambient_specular();
        probes.sg_rough_cutoff = look.ambient.sg_rough_cutoff;
        probes.sg_sharpness = look.ambient.sg_sharpness;
        probes.sg_ambient_spec = look.ambient.sg_ambient_spec;
        probes.cubemap_offset = look.ambient.cubemap_offset;
        return true;
    }
    why = "the level carries no decodable post-process settings, so k_world_ambient_spec is unknown";
    return false;
}

}  // namespace echo::render
