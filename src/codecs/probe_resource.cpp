#include <echo/codecs/probe_resource.hpp>

#include <echo/codecs/bc_decode.hpp>

#include <codec_bytes/byte_reader.hpp>
#include <codec_bytes/byte_writer.hpp>

#include <string>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <string>

namespace echo::codecs {

namespace {

using codec_bytes::ByteReader;
using codec_bytes::ByteWriter;

constexpr std::size_t kHeaderBytes = 344;
constexpr std::size_t kDescriptorBytes = 56;
constexpr std::size_t kTableCount = 6;

struct Descriptor {
    u64 data{};        // +0   runtime pointer
    u64 byte_size{};   // +8
    u64 word16{};      // +16  zero on disk
    u32 alignment{};   // +24
    u32 flags{};       // +28
    u64 grow_chunk{};  // +32
    u64 size{};        // +40
    u64 capacity{};    // +48  the row count the engine reads
};
static_assert(sizeof(Descriptor) == kDescriptorBytes);

std::size_t payload_alignment(u32 alignment) { return std::max<std::size_t>(4, alignment); }

Diagnostic blocking(std::string code, std::string message) {
    Diagnostic d;
    d.severity = Severity::Blocking;
    d.code = std::move(code);
    d.message = std::move(message);
    d.subject = "CGReflectionProbeResourceWin10";
    return d;
}

template <class T>
Result<T> refuse(std::string code, std::string message) {
    return Result<T>(std::vector<Diagnostic>{blocking(std::move(code), std::move(message))});
}

template <class Row>
std::string read_rows(ByteReader& r, const Descriptor& d, std::size_t table, std::vector<Row>& out) {
    const std::string where = "table " + std::to_string(table);
    if (d.data != 0 || d.word16 != 0) return where + ": the descriptor's runtime words are not zero";
    if (d.size != d.capacity) return where + ": size " + std::to_string(d.size) + " != capacity " + std::to_string(d.capacity);
    if (d.capacity > (r.size() / sizeof(Row))) return where + ": the row count runs past the end of the file";
    if (d.byte_size != d.capacity * sizeof(Row)) return where + ": the byte size is not rows x stride";

    const std::size_t align = payload_alignment(d.alignment);
    const std::size_t start = (r.position() + align - 1) / align * align;
    for (std::size_t at = r.position(); at < start && !r.failed(); ++at) {
        if (r.u8() != 0) return where + ": a nonzero padding byte";
    }
    out.resize(static_cast<std::size_t>(d.capacity));
    if (!out.empty()) {
        const std::span<const u8> rows = r.view(r.position(), out.size() * sizeof(Row));
        if (r.failed()) return where + ": " + r.error();
        std::memcpy(out.data(), rows.data(), rows.size());
        r.skip(rows.size());
    }
    return r.failed() ? where + ": " + r.error() : std::string{};
}

template <class Row>
void write_descriptor(ByteWriter& w, const std::vector<Row>& rows, const ProbeTableMeta& meta) {
    Descriptor d;
    d.byte_size = rows.size() * sizeof(Row);
    d.alignment = meta.alignment;
    d.flags = meta.flags;
    d.grow_chunk = meta.grow_chunk;
    d.size = rows.size();
    d.capacity = rows.size();
    w.put(d);
}

template <class Row>
void write_rows(ByteWriter& w, const std::vector<Row>& rows, const ProbeTableMeta& meta) {
    w.align_to(payload_alignment(meta.alignment));
    w.raw({reinterpret_cast<const u8*>(rows.data()), rows.size() * sizeof(Row)});
}

}  // namespace

Result<ReflectionProbeResource> decode_probe_resource(std::span<const u8> bytes) {
    using R = ReflectionProbeResource;
    if (bytes.size() < kHeaderBytes) {
        return refuse<R>("FMT.PROBE.HEADER", "the file is " + std::to_string(bytes.size()) +
                                                 " B, shorter than the 344-B header");
    }
    ByteReader r(bytes.data(), bytes.size());
    std::array<Descriptor, kTableCount> descriptors{};
    for (Descriptor& d : descriptors) d = r.read<Descriptor>();

    R p;
    p.gpumemsize = r.u32();
    p.textureformat = r.u32();
    for (std::size_t t = 0; t < kTableCount; ++t) {
        p.tables[t] = {descriptors[t].grow_chunk, descriptors[t].alignment, descriptors[t].flags};
    }

    std::string error;
    if (error.empty()) error = read_rows(r, descriptors[0], 0, p.boxes);
    if (error.empty()) error = read_rows(r, descriptors[1], 1, p.spheres);
    if (error.empty()) error = read_rows(r, descriptors[2], 2, p.points);
    if (error.empty()) error = read_rows(r, descriptors[3], 3, p.mipcounts);
    if (error.empty()) error = read_rows(r, descriptors[4], 4, p.boundingboxes);
    if (error.empty()) error = read_rows(r, descriptors[5], 5, p.gpuoffsets);
    if (!error.empty()) return refuse<R>("FMT.PROBE.WALK", error);
    if (r.remaining() != 0) {
        return refuse<R>("FMT.PROBE.CLOSURE", "the tables end at byte " + std::to_string(r.position()) + " of " +
                                                  std::to_string(bytes.size()));
    }
    return Result<R>(std::move(p));
}

Result<std::vector<u8>> encode_probe_resource(const ReflectionProbeResource& p) {
    using V = std::vector<u8>;
    const std::size_t probes = p.boundingboxes.size();
    if (p.mipcounts.size() != probes || p.gpuoffsets.size() != probes) {
        return refuse<V>("FMT.PROBE.COUNTS", "per-probe tables disagree: " + std::to_string(p.mipcounts.size()) +
                                                 " mipcounts, " + std::to_string(probes) + " bounding boxes, " +
                                                 std::to_string(p.gpuoffsets.size()) + " gpu offsets");
    }
    if (probes > kMaxReflectionProbes) {
        return refuse<V>("FMT.PROBE.TOO_MANY", std::to_string(probes) + " probes; the shaders address at most " +
                                                   std::to_string(kMaxReflectionProbes) + " cube slices");
    }
    const auto check_indexes = [probes](const auto& rows, const char* table) -> std::string {
        for (std::size_t i = 0; i < rows.size(); ++i) {
            if (rows[i].probeidx >= probes) {
                return std::string(table) + "[" + std::to_string(i) + "] names probe " +
                       std::to_string(rows[i].probeidx) + " of " + std::to_string(probes);
            }
        }
        return {};
    };
    for (const std::string& error : {check_indexes(p.boxes, "boxes"), check_indexes(p.spheres, "spheres"),
                                     check_indexes(p.points, "points")}) {
        if (!error.empty()) return refuse<V>("FMT.PROBE.INDEX", error);
    }
    for (std::size_t i = 0; i < probes; ++i) {
        const u64 start = p.gpuoffsets[i];
        const u64 end = i + 1 < probes ? p.gpuoffsets[i + 1] : p.gpumemsize;
        const bool one_cube = p.textureformat != kProbeTextureFormatBc6hUf || end - start == kProbeCubeBytes;
        if (start >= end || end > p.gpumemsize || !one_cube) {
            return refuse<V>("FMT.PROBE.GPU", "probe " + std::to_string(i) + " spans GPU data bytes " +
                                                  std::to_string(start) + ".." + std::to_string(end) + " of " +
                                                  std::to_string(p.gpumemsize) + "; each probe needs its own " +
                                                  std::to_string(kProbeCubeBytes) + "-byte cube inside the GPU data");
        }
    }
    const auto zero = std::find(p.mipcounts.begin(), p.mipcounts.end(), 0u);
    if (zero != p.mipcounts.end()) {
        return refuse<V>("FMT.PROBE.MIPCOUNT0",
                         "probe " + std::to_string(zero - p.mipcounts.begin()) +
                             " has mipcount 0; the engine then creates no cube array and the level's "
                             "ambient specular is black");
    }

    ByteWriter w;
    write_descriptor(w, p.boxes, p.tables[0]);
    write_descriptor(w, p.spheres, p.tables[1]);
    write_descriptor(w, p.points, p.tables[2]);
    write_descriptor(w, p.mipcounts, p.tables[3]);
    write_descriptor(w, p.boundingboxes, p.tables[4]);
    write_descriptor(w, p.gpuoffsets, p.tables[5]);
    w.u32(p.gpumemsize);
    w.u32(p.textureformat);
    write_rows(w, p.boxes, p.tables[0]);
    write_rows(w, p.spheres, p.tables[1]);
    write_rows(w, p.points, p.tables[2]);
    write_rows(w, p.mipcounts, p.tables[3]);
    write_rows(w, p.boundingboxes, p.tables[4]);
    write_rows(w, p.gpuoffsets, p.tables[5]);
    return Result<V>(w.take());
}

Result<std::vector<ProbeCubeBlocks>> decode_probe_sidecar(std::span<const u8> bytes) {
    using R = std::vector<ProbeCubeBlocks>;
    if (bytes.size() % kProbeCubeBytes != 0 || bytes.size() / kProbeCubeBytes > kMaxReflectionProbes) {
        return refuse<R>("FMT.PROBE.SIDECAR", "the reflection cube file is " + std::to_string(bytes.size())
                                                  + " bytes, not a whole number of cubes (at most "
                                                  + std::to_string(kMaxReflectionProbes) + ")");
    }
    R cubes(bytes.size() / kProbeCubeBytes);
    const u8* at = bytes.data();
    for (ProbeCubeBlocks& cube : cubes) {
        for (std::vector<u8>& face : cube.faces) {
            face.assign(at, at + kProbeFaceBytes);
            at += kProbeFaceBytes;
        }
    }
    return cubes;
}

Result<std::vector<u8>> encode_probe_sidecar(std::span<const ProbeCubeBlocks> cubes) {
    using R = std::vector<u8>;
    if (cubes.size() > kMaxReflectionProbes) {
        return refuse<R>("FMT.PROBE.SIDECAR", std::to_string(cubes.size()) + " reflection cubes; the engine samples at most "
                                                  + std::to_string(kMaxReflectionProbes));
    }
    R bytes;
    bytes.reserve(cubes.size() * kProbeCubeBytes);
    for (std::size_t i = 0; i < cubes.size(); ++i) {
        for (const std::vector<u8>& face : cubes[i].faces) {
            if (face.size() != kProbeFaceBytes) {
                return refuse<R>("FMT.PROBE.SIDECAR", "reflection cube " + std::to_string(i) + " has a face of "
                                                          + std::to_string(face.size()) + " bytes, not one 256^2 BC6H mip chain ("
                                                          + std::to_string(kProbeFaceBytes) + ")");
            }
            bytes.insert(bytes.end(), face.begin(), face.end());
        }
    }
    return bytes;
}

std::optional<std::array<f32, 3>> probe_environment(std::span<const u8> sidecar) {
    Result<std::vector<ProbeCubeBlocks>> cubes = decode_probe_sidecar(sidecar);
    if (!cubes.ok() || cubes.value().empty()) return std::nullopt;
    constexpr u32 kSide = 256, kTopMipBytes = kSide * kSide;   // BC6H: one byte per texel
    constexpr int kBinsPerEv = 32, kLowestEv = -14, kBins = 20 * kBinsPerEv;
    struct Bin {
        u64 count{};
        double rgb[3]{};
    };
    std::vector<Bin> bins(kBins);
    u64 total = 0, neutral = 0;
    for (const ProbeCubeBlocks& cube : cubes.value()) {
        for (const std::vector<u8>& face : cube.faces) {
            const std::vector<u16> texels = decode_bc6h_uf16({face.data(), kTopMipBytes}, kSide, kSide);
            for (std::size_t t = 0; t < texels.size(); t += 4) {
                ++total;
                const f32 c[3]{std::max(0.f, half_to_float(texels[t])), std::max(0.f, half_to_float(texels[t + 1])),
                               std::max(0.f, half_to_float(texels[t + 2]))};
                const f32 hi = std::max({c[0], c[1], c[2]}), lo = std::min({c[0], c[1], c[2]});
                const f32 luminance = 0.2126f * c[0] + 0.7152f * c[1] + 0.0722f * c[2];
                if (!(luminance > 1e-4f) || hi - lo >= 0.01f * hi) continue;
                ++neutral;
                const int bin = static_cast<int>(std::floor((std::log2(luminance) - kLowestEv) * kBinsPerEv));
                if (bin < 0 || bin >= kBins) continue;
                ++bins[bin].count;
                for (int k = 0; k < 3; ++k) bins[bin].rgb[k] += c[k];
            }
        }
    }
    if (neutral * 50 <= total) return std::nullopt;
    for (int b = 0; b < kBins; ++b) {
        if (bins[b].count * 100 < total) continue;
        Bin plateau;
        for (int n = std::max(0, b - 1); n <= std::min(kBins - 1, b + 1); ++n) {
            plateau.count += bins[n].count;
            for (int k = 0; k < 3; ++k) plateau.rgb[k] += bins[n].rgb[k];
        }
        const double count = static_cast<double>(plateau.count);
        return std::array<f32, 3>{static_cast<f32>(plateau.rgb[0] / count), static_cast<f32>(plateau.rgb[1] / count),
                                  static_cast<f32>(plateau.rgb[2] / count)};
    }
    return std::nullopt;
}

}  // namespace echo::codecs
