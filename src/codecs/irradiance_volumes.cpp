#include <echo/codecs/irradiance_volumes.hpp>

#include <codec_bytes/byte_reader.hpp>
#include <codec_bytes/byte_writer.hpp>

#include <cstring>
#include <string>
#include <utility>

namespace echo::codecs {

namespace {

using codec_bytes::ByteReader;
using codec_bytes::ByteWriter;

template <class T>
Result<T> refuse(std::string code, std::string message) {
    Diagnostic d;
    d.severity = Severity::Blocking;
    d.code = std::move(code);
    d.message = std::move(message);
    d.subject = "CGIrradianceVolumesData";
    return Result<T>(std::vector<Diagnostic>{std::move(d)});
}

template <class Row>
void read_rows(ByteReader& r, u64 count, std::vector<Row>& out) {
    if (count > r.remaining() / sizeof(Row)) {
        r.fail("a row count runs past the end of the block");
        return;
    }
    out.resize(static_cast<std::size_t>(count));
    if (count == 0) return;
    std::memcpy(out.data(), r.view(r.position(), out.size() * sizeof(Row)).data(), out.size() * sizeof(Row));
    r.skip(out.size() * sizeof(Row));
}

template <class Row>
void read_table(ByteReader& r, std::vector<Row>& out) {
    const u32 count = r.u32();
    read_rows(r, count, out);
}

template <class Row>
void read_memblock(ByteReader& r, std::vector<Row>& out) {
    const u32 bytes = r.u32();
    if (bytes % sizeof(Row) != 0) {
        r.fail("a sample block's size is not a whole number of samples");
        return;
    }
    read_rows(r, bytes / sizeof(Row), out);
}

template <class Row>
void write_table(ByteWriter& w, const std::vector<Row>& rows) {
    w.u32(static_cast<u32>(rows.size()));
    w.raw({reinterpret_cast<const u8*>(rows.data()), rows.size() * sizeof(Row)});
}

template <class Row>
void write_memblock(ByteWriter& w, const std::vector<Row>& rows) {
    w.u32(static_cast<u32>(rows.size() * sizeof(Row)));
    w.raw({reinterpret_cast<const u8*>(rows.data()), rows.size() * sizeof(Row)});
}

// Whether `count` samples of `stride` bytes starting `offset` bytes in fit a block of `rows` samples.
bool fits(u64 offset, u64 count, u64 stride, std::size_t rows) {
    const u64 block = static_cast<u64>(rows) * stride;
    return offset <= block && count <= (block - offset) / stride;
}

}  // namespace

Result<IrradianceVolumesData> decode_irradiance_volumes(std::span<const u8> bytes) {
    IrradianceVolumesData v;
    ByteReader r(bytes.data(), bytes.size());
    read_table(r, v.volumes);
    read_table(r, v.texturenames);
    read_table(r, v.dirshadowvolumenames);
    read_table(r, v.lightshadowvolumenames);
    read_table(r, v.diffusetexturenames);
    read_memblock(r, v.samples);
    read_memblock(r, v.dirshadowsamples);
    read_memblock(r, v.lightshadowsamples);
    read_memblock(r, v.diffusesamples);
    r.skip(sizeof(u64));
    if (r.failed()) {
        return refuse<IrradianceVolumesData>("FMT.IRRADIANCE.WALK", std::string("the walk failed at byte ") +
                                                                        std::to_string(r.position()) + ": " + r.error());
    }
    if (r.remaining() != 0) {
        return refuse<IrradianceVolumesData>("FMT.IRRADIANCE.CLOSURE", "the walk ended at byte " +
                                                                           std::to_string(r.position()) + " of " +
                                                                           std::to_string(bytes.size()));
    }
    return Result<IrradianceVolumesData>(std::move(v));
}

Result<std::vector<u8>> encode_irradiance_volumes(const IrradianceVolumesData& v) {
    using V = std::vector<u8>;
    const std::pair<const char*, std::size_t> per_volume_tables[] = {
        {"dirshadowvolumenames", v.dirshadowvolumenames.size()},
        {"lightshadowvolumenames", v.lightshadowvolumenames.size()},
        {"diffusetexturenames", v.diffusetexturenames.size()},
    };
    for (const auto& [table, names] : per_volume_tables) {
        if (names != v.volumes.size()) {
            return refuse<V>("FMT.IRRADIANCE.NAMES", std::string(table) + " holds " + std::to_string(names) +
                                                         " names for " + std::to_string(v.volumes.size()) +
                                                         " volumes; the engine binds one per volume");
        }
    }
    for (std::size_t i = 0; i < v.volumes.size(); ++i) {
        const IrradianceVolume& vol = v.volumes[i];
        const std::string which = "volume " + std::to_string(i);
        if (vol.basistype != 0) {
            return refuse<V>("FMT.IRRADIANCE.BASIS", which + " has basistype " + std::to_string(vol.basistype) +
                                                         "; the engine accepts only 0");
        }
        const u64 light_shadow_count = vol.shadowbake != 0 ? vol.samplecount : 1;
        const bool in_range =
            fits(vol.sampleoffset, vol.samplecount, sizeof(IrradianceSample), v.samples.size()) &&
            fits(vol.diffusesampleoffset, vol.samplecount, sizeof(DiffuseSample), v.diffusesamples.size()) &&
            fits(vol.dirshadowsampleoffset, vol.samplecount, sizeof(u16), v.dirshadowsamples.size()) &&
            fits(vol.lightshadowsampleoffset, light_shadow_count, sizeof(u16), v.lightshadowsamples.size()) &&
            fits(vol.textureoffset, 4, 1, v.texturenames.size());
        if (!in_range) {
            return refuse<V>("FMT.IRRADIANCE.RANGE", which + "'s samples or texture names fall outside their tables");
        }
    }

    ByteWriter w;
    write_table(w, v.volumes);
    write_table(w, v.texturenames);
    write_table(w, v.dirshadowvolumenames);
    write_table(w, v.lightshadowvolumenames);
    write_table(w, v.diffusetexturenames);
    write_memblock(w, v.samples);
    write_memblock(w, v.dirshadowsamples);
    write_memblock(w, v.lightshadowsamples);
    write_memblock(w, v.diffusesamples);
    w.u64(0);
    return Result<V>(w.take());
}

}  // namespace echo::codecs
