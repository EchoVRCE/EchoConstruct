// F8 reflection probes for a Quest export (QUEST_EXPORT_DESIGN §4 C3): the inverse of pc_probe_set.
// Every set is ASTC 8x8, as in every stock Quest level, unless a texture override names another footprint.
#include <echo/quest/steps_texture.hpp>

#include <echo/codecs/bc_decode.hpp>
#include <echo/codecs/probe_resource.hpp>
#include <echo/foundation/worker_pool.hpp>
#include <echo/quest/steps_smalldiff.hpp>

#include <algorithm>
#include <cmath>

namespace echo::quest {
namespace {

constexpr u32 kFaceSize = 256, kMips = 9, kFaces = 6;
constexpr u32 kDxgiRgba8Unorm = 28;
constexpr std::string_view kProbeSourceName = "reflection probe";

template <class T>
Result<T> refusal(std::string code, std::string message) {
    return Result<T>(std::vector<Diagnostic>{Diagnostic{Severity::Blocking, std::move(code), std::move(message), "CGReflectionProbeResource", std::nullopt}});
}

template <class T, class R>
Result<T> pass_on(const R& r) {
    return Result<T>(std::vector<Diagnostic>(r.diagnostics().begin(), r.diagnostics().end()));
}

u32 mip_size(u32 mip) { return kFaceSize >> mip; }

std::size_t bc6h_mip_bytes(u32 mip) {
    const u32 padded = std::max(mip_size(mip), 4u);
    return std::size_t(padded / 4) * (padded / 4) * 16;
}

// Radiance as colour x alpha x kQuestProbeRange. Alpha takes the root of the brightness, not all of it as stock's does:
// 8x8 blocks then keep dark walls (median error 8 % against 56 % on mpl_lobby_b2) and the reader's product is the same.
void split_texel(const u16* half, u8* rgba, u64& clipped) {
    float rgb[3];
    for (int c = 0; c < 3; ++c) rgb[c] = codecs::half_to_float(half[c]) / kQuestProbeRange;
    const float top = std::max({rgb[0], rgb[1], rgb[2]});
    clipped += top > 1.0f;
    const float alpha = std::clamp(std::ceil(std::sqrt(top) * 255.0f), 1.0f, 255.0f);
    for (int c = 0; c < 3; ++c) rgba[c] = u8(std::lround(std::min(rgb[c] * 255.0f / alpha, 1.0f) * 255.0f));
    rgba[3] = u8(alpha);
}

std::vector<QuestSourceLevel> split_face(std::span<const u8> face, u64& clipped) {
    std::vector<QuestSourceLevel> mips;
    std::size_t at = 0;
    for (u32 mip = 0; mip < kMips; ++mip) {
        const u32 size = mip_size(mip), padded = std::max(size, 4u);
        const std::vector<u16> half = codecs::decode_bc6h_uf16(face.subspan(at, bc6h_mip_bytes(mip)), padded, padded);
        QuestSourceLevel lv{size, size, std::vector<u8>(std::size_t(size) * size * 4), {}};
        for (u32 y = 0; y < size; ++y)
            for (u32 x = 0; x < size; ++x)
                split_texel(&half[(std::size_t(y) * padded + x) * 4], &lv.rgba8[(std::size_t(y) * size + x) * 4], clipped);
        mips.push_back(std::move(lv));
        at += bc6h_mip_bytes(mip);
    }
    return mips;
}

// Face 0 is the texture's own chain, faces 1-5 its layers, so one encode covers the whole cube.
QuestSourceTexture probe_source(std::span<const u8> sidecar, std::size_t probe, u64& clipped) {
    const auto pc_face = [&](u32 face) {
        return sidecar.subspan(probe * codecs::kProbeCubeBytes + face * codecs::kProbeFaceBytes, codecs::kProbeFaceBytes);
    };
    QuestSourceTexture t{std::string(kProbeSourceName), kDxgiRgba8Unorm, false, TextureRole::Data, {}, {}};
    t.levels = split_face(pc_face(0), clipped);
    for (u32 face = 1; face < kFaces; ++face) t.layers.push_back(split_face(pc_face(face), clipped));
    return t;
}

std::string shape_error(const codecs::ReflectionProbeResource& set, std::size_t sidecar_bytes) {
    const std::size_t n = set.gpuoffsets.size();
    bool shaped = sidecar_bytes == n * codecs::kProbeCubeBytes && set.gpumemsize == sidecar_bytes;
    for (std::size_t i = 0; i < n && shaped; ++i)
        shaped = set.gpuoffsets[i] == i * codecs::kProbeCubeBytes && i < set.mipcounts.size() && set.mipcounts[i] == kMips;
    if (shaped) return {};
    return std::to_string(n) + " probes over " + std::to_string(sidecar_bytes) + " sidecar bytes are not 256^2 x 9-mip BC6H cubes back to back";
}

}  // namespace

u32 quest_probe_face_bytes(Footprint fp) {
    u32 bytes = 0;
    for (u32 mip = 0; mip < kMips; ++mip)
        bytes += fp.raw() ? mip_size(mip) * mip_size(mip) * 4 : ((mip_size(mip) + fp.w - 1) / fp.w) * ((mip_size(mip) + fp.h - 1) / fp.h) * 16;
    return bytes;
}

Result<ProbeTranscode> quest_probe_set(std::span<const u8> pc_resource, std::span<const u8> pc_sidecar, const QuestEncodeOptions& encode,
                                       const QuestTextureOverride* forced) {
    const bool keep_pc_format = quest_encode_test_seams().probe_keeps_pc_format;
    Result<codecs::ReflectionProbeResource> decoded = codecs::decode_probe_resource(pc_resource);
    if (!decoded.ok()) return pass_on<ProbeTranscode>(decoded);
    codecs::ReflectionProbeResource set = std::move(decoded.value());
    if (set.gpuoffsets.empty()) {
        SmallDiffResult r = quest_small_diff(SmallDiffKind::ReflectionProbe, pc_resource);
        if (r.kept) return refusal<ProbeTranscode>("QUEST.PROBE.FORMAT", r.reason);
        ProbeTranscode out;
        out.resource = keep_pc_format ? std::vector<u8>(pc_resource.begin(), pc_resource.end()) : std::move(r.bytes);
        out.quest_format = kQuestProbeTextureFormat;
        return out;
    }
    if (set.textureformat != codecs::kProbeTextureFormatBc6hUf)
        return refusal<ProbeTranscode>("QUEST.PROBE.FORMAT", "texture format " + std::to_string(set.textureformat) + " is not BC6H");
    if (std::string error = shape_error(set, pc_sidecar.size()); !error.empty()) return refusal<ProbeTranscode>("QUEST.PROBE.SIDECAR", error);

    ProbeTranscode out;
    out.overridden = forced && forced->footprint;
    out.footprint = out.overridden ? *forced->footprint : kQuestProbeFootprint;
    // Only the footprint applies: the engine's probe array is 256^2 x 9 mips, so a size cap cannot.
    QuestTextureOverrides rows;
    rows[std::string(kProbeSourceName)].footprint = out.footprint;
    QuestEncodeOptions options = encode;
    options.overrides = &rows;

    const std::size_t n = set.gpuoffsets.size(), cube_bytes = std::size_t(quest_probe_face_bytes(out.footprint)) * kFaces;
    out.sidecar.reserve(n * cube_bytes);
    u64 clipped = 0;
    // Decoded in batches so a 90-probe set never holds all its texels at once.
    const std::size_t batch = std::clamp<std::size_t>(background_workers(), 1, 16);
    for (std::size_t from = 0; from < n; from += batch) {
        std::vector<QuestSourceTexture> sources;
        for (std::size_t probe = from; probe < std::min(n, from + batch); ++probe) sources.push_back(probe_source(pc_sidecar, probe, clipped));
        for (const Result<QuestEncodedTexture>& e : encode_textures_for_quest(sources, options)) {
            if (!e.ok()) return pass_on<ProbeTranscode>(e);
            const std::size_t before = out.sidecar.size();
            const auto append = [&](const std::vector<std::vector<u8>>& face) {
                for (const std::vector<u8>& mip : face) out.sidecar.insert(out.sidecar.end(), mip.begin(), mip.end());
            };
            append(e.value().levels);
            for (const std::vector<std::vector<u8>>& face : e.value().layer_levels) append(face);
            if (out.sidecar.size() - before != cube_bytes)
                return refusal<ProbeTranscode>("QUEST.PROBE.SIDECAR", "a transcoded cube is " + std::to_string(out.sidecar.size() - before) +
                                                                          " bytes, not " + std::to_string(cube_bytes));
            out.quest_format = e.value().quest_format;
        }
    }
    out.clipped_fraction = double(clipped) / double(u64(n) * kFaces * (quest_probe_face_bytes(kRawFootprint) / 4));
    // The codec refuses BC6H word 59 over ASTC-sized cubes, so the mutant keeps the whole PC table, as the no-GPU path does.
    if (keep_pc_format) {
        out.resource.assign(pc_resource.begin(), pc_resource.end());
        return out;
    }
    for (std::size_t i = 0; i < n; ++i) set.gpuoffsets[i] = static_cast<u32>(i * cube_bytes);
    set.gpumemsize = static_cast<u32>(n * cube_bytes);
    set.textureformat = out.quest_format;
    Result<std::vector<u8>> resource = codecs::encode_probe_resource(set);
    if (!resource.ok()) return pass_on<ProbeTranscode>(resource);
    out.resource = std::move(resource.value());
    return out;
}

}  // namespace echo::quest
