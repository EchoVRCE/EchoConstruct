#include <echo/codecs/sound_volumes.hpp>

#include <codec_bytes/byte_reader.hpp>
#include <codec_bytes/byte_writer.hpp>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <string>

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
    d.subject = "SGSoundVolumeData";
    return Result<T>(std::vector<Diagnostic>{std::move(d)});
}

template <class Row>
void read_table(ByteReader& r, std::vector<Row>& out) {
    const u32 count = r.read<u32>();
    if (r.failed()) return;
    if (count > r.remaining() / sizeof(Row)) {
        r.fail("a row count runs past the end of the block");
        return;
    }
    out.resize(count);
    if (count == 0) return;
    std::memcpy(out.data(), r.view(r.position(), count * sizeof(Row)).data(), count * sizeof(Row));
    r.skip(count * sizeof(Row));
}

template <class Row>
void write_table(ByteWriter& w, const std::vector<Row>& rows) {
    w.u32(static_cast<u32>(rows.size()));
    for (const Row& row : rows) w.put(row);
}

// Every nested count is bounded by the bytes left, so a corrupt count cannot allocate past the block.
bool count_fits(ByteReader& r, u32 count, std::size_t min_row) {
    if (count <= r.remaining() / min_row) return true;
    r.fail("a nested count runs past the end of the block");
    return false;
}

void read_volume(ByteReader& r, SoundVolume& v) {
    v.name = r.read<u64>();
    v.id = r.read<u64>();
    read_table(r, v.aux_sends);
    v.reserved = r.read<u64>();
    const u32 events = r.read<u32>();
    if (r.failed() || !count_fits(r, events, 3 * sizeof(u32))) return;
    v.events.resize(events);
    for (SoundVolumeEvent& e : v.events) {
        e.event = r.read<u32>();
        e.value = r.read<f32>();
        read_table(r, e.members);
        if (r.failed()) return;
    }
    read_table(r, v.portal_ids);
    const u32 hulls = r.read<u32>();
    if (r.failed() || !count_fits(r, hulls, 3 * sizeof(u32) + sizeof(SoundVolumeBox))) return;
    v.hulls.resize(hulls);
    for (SoundVolumeHull& h : v.hulls) {
        read_table(r, h.planes);
        h.bounds = r.read<SoundVolumeBox>();
        read_table(r, h.points);
        if (r.failed()) return;
    }
    read_table(r, v.links);
}

}  // namespace

namespace {

using Point = std::array<double, 3>;

Point cross(const SoundPlane& a, const SoundPlane& b) {
    return {double(a[1]) * b[2] - double(a[2]) * b[1], double(a[2]) * b[0] - double(a[0]) * b[2],
            double(a[0]) * b[1] - double(a[1]) * b[0]};
}

}  // namespace

std::string sound_hull_law(const SoundVolumeHull& h) {
    constexpr double kTol = 2e-2;
    if (h.planes.size() < 4) return "a hull needs at least 4 planes to close";
    for (const SoundPlane& pl : h.planes) {
        const double len = std::sqrt(double(pl[0]) * pl[0] + double(pl[1]) * pl[1] + double(pl[2]) * pl[2]);
        if (std::fabs(len - 1.0) > 1e-3) return "a plane normal is not unit length (" + std::to_string(len) + ")";
    }
    // The hull's corners are the plane triples' intersections that lie inside every plane.
    Point lo{1e30, 1e30, 1e30}, hi{-1e30, -1e30, -1e30};
    std::size_t corners = 0;
    const std::size_t n = h.planes.size();
    for (std::size_t a = 0; a < n; ++a) {
        for (std::size_t b = a + 1; b < n; ++b) {
            for (std::size_t c = b + 1; c < n; ++c) {
                const SoundPlane& A = h.planes[a];
                const SoundPlane& B = h.planes[b];
                const SoundPlane& C = h.planes[c];
                const Point bc = cross(B, C), ca = cross(C, A), ab = cross(A, B);
                const double det = A[0] * bc[0] + A[1] * bc[1] + A[2] * bc[2];
                if (std::fabs(det) < 1e-9) continue;
                Point p;
                for (int k = 0; k < 3; ++k) p[k] = (A[3] * bc[k] + B[3] * ca[k] + C[3] * ab[k]) / det;
                bool inside = true;
                for (const SoundPlane& pl : h.planes) inside = inside && pl[0] * p[0] + pl[1] * p[1] + pl[2] * p[2] - pl[3] <= kTol;
                if (!inside) continue;
                ++corners;
                for (int k = 0; k < 3; ++k) {
                    lo[k] = std::min(lo[k], p[k]);
                    hi[k] = std::max(hi[k], p[k]);
                }
            }
        }
    }
    if (corners < 4) return "the planes enclose no volume (normals point out: inside is n.p <= d)";
    const Point box_lo{h.bounds.min.x, h.bounds.min.y, h.bounds.min.z};
    const Point box_hi{h.bounds.max.x, h.bounds.max.y, h.bounds.max.z};
    for (int k = 0; k < 3; ++k) {
        if (std::fabs(lo[k] - box_lo[k]) > kTol || std::fabs(hi[k] - box_hi[k]) > kTol) {
            return "the box is not the hull's bounds (axis " + std::to_string(k) + ": hull " + std::to_string(lo[k]) + ".." +
                   std::to_string(hi[k]) + ", box " + std::to_string(box_lo[k]) + ".." + std::to_string(box_hi[k]) + ")";
        }
    }
    return {};
}

Result<SoundVolumesData> decode_sound_volumes(std::span<const u8> bytes) {
    SoundVolumesData data;
    ByteReader r(bytes.data(), bytes.size());
    const u32 count = r.read<u32>();
    if (!r.failed() && count_fits(r, count, 3 * sizeof(u64) + 5 * sizeof(u32))) {
        data.volumes.resize(count);
        for (SoundVolume& v : data.volumes) {
            read_volume(r, v);
            if (r.failed()) break;
        }
    }
    if (r.failed()) {
        return refuse<SoundVolumesData>("FMT.SOUNDVOL.WALK", "the walk failed at byte " + std::to_string(r.position()) +
                                                                 ": " + r.error());
    }
    if (r.remaining() != 0) {
        return refuse<SoundVolumesData>("FMT.SOUNDVOL.CLOSURE", "the walk ended at byte " + std::to_string(r.position()) +
                                                                    " of " + std::to_string(bytes.size()));
    }
    return Result<SoundVolumesData>(std::move(data));
}

Result<std::vector<u8>> encode_sound_volumes(const SoundVolumesData& data) {
    for (std::size_t i = 0; i < data.volumes.size(); ++i) {
        for (const SoundVolumeHull& h : data.volumes[i].hulls) {
            const std::string law = sound_hull_law(h);
            if (!law.empty()) return refuse<std::vector<u8>>("FMT.SOUNDVOL.HULL", "volume " + std::to_string(i) + ": " + law);
        }
    }
    ByteWriter w;
    w.u32(static_cast<u32>(data.volumes.size()));
    for (const SoundVolume& v : data.volumes) {
        w.u64(v.name);
        w.u64(v.id);
        write_table(w, v.aux_sends);
        w.u64(v.reserved);
        w.u32(static_cast<u32>(v.events.size()));
        for (const SoundVolumeEvent& e : v.events) {
            w.u32(e.event);
            w.f32(e.value);
            write_table(w, e.members);
        }
        write_table(w, v.portal_ids);
        w.u32(static_cast<u32>(v.hulls.size()));
        for (const SoundVolumeHull& h : v.hulls) {
            write_table(w, h.planes);
            w.put(h.bounds);
            write_table(w, h.points);
        }
        write_table(w, v.links);
    }
    const auto out = w.bytes();
    return Result<std::vector<u8>>(std::vector<u8>(out.begin(), out.end()));
}

SoundVolumeHull box_hull(const Vec3& c, const Vec3& h) {
    SoundVolumeHull hull;
    hull.planes = {
        SoundPlane{1, 0, 0, c.x + h.x}, SoundPlane{0, 1, 0, c.y + h.y}, SoundPlane{0, 0, 1, c.z + h.z},
        SoundPlane{-1, 0, 0, h.x - c.x}, SoundPlane{0, -1, 0, h.y - c.y}, SoundPlane{0, 0, -1, h.z - c.z},
    };
    hull.bounds = {Vec3{c.x + h.x, c.y + h.y, c.z + h.z}, Vec3{c.x - h.x, c.y - h.y, c.z - h.z}};
    return hull;
}

}  // namespace echo::codecs
