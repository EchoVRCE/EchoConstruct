#include <echo/bakes/bake.hpp>
#include <echo/bakes/bake_inputs.hpp>
#include <echo/bakes/probe_set.hpp>
#include <echo/foundation/primitives.hpp>
#include <echo/codecs/probe_resource.hpp>

#include <algorithm>
#include <string>

namespace echo::bakes {

namespace {

constexpr ResourceTypeHash kProbeSidecarType{0x5004F0B9F6645271ull};
constexpr u32 kFaceSize = 256;
constexpr u32 kMips = 9;
constexpr u32 kMaxEncodeHeight = 16384;   // the D3D11 texture limit behind the GPU encoder

Diagnostic probe_refusal(std::string code, std::string message) {
    return {Severity::Blocking, std::move(code), std::move(message), "encode_probes", {}};
}

std::size_t mip_offset(u32 mip) {
    std::size_t halves = 0;
    for (u32 m = 0; m < mip; ++m) halves += static_cast<std::size_t>(kFaceSize >> m) * (kFaceSize >> m) * 4;
    return halves;
}

// One face-mip as a whole number of 4 x 4 blocks: the 2 x 2 and 1 x 1 mips repeat their edge texels,
// and the engine reads only the block's top-left corner of them.
void append_padded(std::vector<u16>& image, const u16* texels, u32 size) {
    const u32 padded = std::max(size, 4u);
    for (u32 y = 0; y < padded; ++y) {
        for (u32 x = 0; x < padded; ++x) {
            const u16* t = texels + (static_cast<std::size_t>(std::min(y, size - 1)) * size + std::min(x, size - 1)) * 4;
            image.insert(image.end(), t, t + 4);
        }
    }
}

}  // namespace

Result<ProbeArtifacts> encode_probes(const RawProbes& raw, const BakeInputs& in, codecs::BcEncoder& encoder) {
    using R = Result<ProbeArtifacts>;
    if (raw.cubes.size() != in.probes.size()) {
        return R({probe_refusal("BAKE.PROBE.COUNT", "the bake holds " + std::to_string(raw.cubes.size())
                                                        + " cubes for a level with " + std::to_string(in.probes.size())
                                                        + " probes.")});
    }
    const std::size_t face_halves = mip_offset(kMips);
    for (std::size_t i = 0; i < raw.cubes.size(); ++i) {
        const ProbeCube& c = raw.cubes[i];
        const std::string which = "probe " + std::to_string(i);
        if (c.mips == 0) {
            return R({probe_refusal("BAKE.PROBE.MIPCOUNT0", which + " has no mips; the engine drops every cube of the level.")});
        }
        if (c.index != in.probes[i].index || c.face_size != kFaceSize || c.mips != kMips) {
            return R({probe_refusal("BAKE.PROBE.SHAPE", which + " is index " + std::to_string(c.index) + ", "
                                                            + std::to_string(c.face_size) + "^2 x "
                                                            + std::to_string(c.mips) + " mips; the level needs index "
                                                            + std::to_string(in.probes[i].index) + ", 256^2 x 9.")});
        }
        for (const std::vector<u16>& face : c.faces) {
            if (face.size() != face_halves) {
                return R({probe_refusal("BAKE.PROBE.SHAPE", which + " has a face of " + std::to_string(face.size())
                                                                + " halves, not a 9-mip chain of "
                                                                + std::to_string(face_halves) + ".")});
            }
        }
    }

    ProbeArtifacts out;
    out.key = raw.key;
    out.captured_over = in.stock_state.lightmap_is_stock ? stock_lighting_id(in) : in.keys.lighting;
    out.quality = in.quality;
    out.baker_version = in.baker_version;
    out.baker_build = in.baker_build;
    out.report = raw.report;

    // The tables ship with the cubes they index, so a set and its sidecar never disagree on N.
    Result<codecs::ReflectionProbeResource> tables =
        author_probe_tables(probe_set_of(in), in.probe_base.value_or(codecs::ReflectionProbeResource{}));
    if (!tables.ok()) return R(std::vector<Diagnostic>(tables.diagnostics().begin(), tables.diagnostics().end()));
    Result<std::vector<u8>> table_bytes = codecs::encode_probe_resource(tables.value());
    if (!table_bytes.ok()) return R(std::vector<Diagnostic>(table_bytes.diagnostics().begin(), table_bytes.diagnostics().end()));
    ArtifactFile table_file{ArtifactRole::ProbeResource, static_cast<ResourceTypeHash>(static_cast<u64>(rad_hash(kProbeType))), Symbol64{0},
                            std::string(kProbeType), std::move(table_bytes.value())};
    if (raw.cubes.empty()) {   // the 344-byte empty resource: no cube payload
        out.files.push_back(std::move(table_file));
        return R(std::move(out));
    }

    // Mip-major, every face of every cube stacked in one image per encoder call, so the encoder
    // prepares once per mip size rather than once per face.
    std::vector<codecs::ProbeCubeBlocks> cubes(raw.cubes.size());
    const std::size_t faces_total = raw.cubes.size() * 6;
    std::vector<u16>  image;
    std::vector<u8>   blocks;
    for (u32 m = 0; m < kMips; ++m) {
        const u32         size = kFaceSize >> m;
        const u32         padded = std::max(size, 4u);
        const std::size_t face_bytes = static_cast<std::size_t>(padded / 4) * (padded / 4) * 16;
        const std::size_t per_call = kMaxEncodeHeight / padded;
        for (std::size_t first = 0; first < faces_total; first += per_call) {
            const std::size_t count = std::min(per_call, faces_total - first);
            image.clear();
            image.reserve(count * padded * padded * 4);
            for (std::size_t k = first; k < first + count; ++k) {
                append_padded(image, raw.cubes[k / 6].faces[k % 6].data() + mip_offset(m), size);
            }
            const Status encoded =
                encoder.bc6h_uf16(image, padded, static_cast<u32>(count * padded), in.preset.bc6h, blocks);
            if (!encoded.ok()) return R(std::vector<Diagnostic>(encoded.diagnostics().begin(), encoded.diagnostics().end()));
            for (std::size_t k = first; k < first + count; ++k) {
                const u8* face = blocks.data() + (k - first) * face_bytes;
                std::vector<u8>& dst = cubes[k / 6].faces[k % 6];
                dst.insert(dst.end(), face, face + face_bytes);
            }
        }
    }
    Result<std::vector<u8>> cube_payload = codecs::encode_probe_sidecar(cubes);
    if (!cube_payload.has_value()) return R(std::vector<Diagnostic>(cube_payload.diagnostics().begin(), cube_payload.diagnostics().end()));
    out.files.push_back({ArtifactRole::ProbeSidecar, kProbeSidecarType, Symbol64{0}, "0x5004F0B9F6645271",
                         std::move(cube_payload.value())});
    out.files.push_back(std::move(table_file));
    return R(std::move(out));
}

}  // namespace echo::bakes
