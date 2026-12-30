// CGMeshListResourceWin10 -- see include/echo/codecs/meshlist_resource.hpp.
//
// THE CONTAINER, read off the engine and not off a name:
//
//   CGMeshListResource::Attach(SResourceAttachContext&)
//       CGMeshListData::AttachToStream(this+112, stream)
//       if (*(u64*)(this+680))                 -- data +568, the GPU byte count
//           map the sidecar stream at context+48, then walk the buffers.
//
//   CGMeshListData::AttachToStream(CStream&)
//       TEN count-prefixed tables, in this order, each:
//           u32 count                        Read(4, &count, 1)          -- CStream vtbl+72
//           Align(2, (alignment-1) & ~3)                                 -- CStream vtbl+56
//           count * stride bytes             MapBlock                    -- CStream vtbl+88
//       then u32 @data+560, u32 @data+564, u64 @data+568.
//
//       The strides are the literal multipliers in AttachToStream's own MapBlock calls:
//           152 112 336 336 16 16 4 4 16 24.
//
//       NO ALIGNMENT PADDING IS EVER APPLIED.  CGMeshListData's constructor builds every
//       CMemBlock with alignment 0 (CMemBlock(this, 0, 0, alloc)),
//       and the align call is guarded by `if (!alignment || ((alignment-1) & ~3) == 0) skip`.
//       The corpus agrees: the walk lands exactly on EOF on 626/626 files with zero pad.
//
//   The 56-byte all-zero stock stub (61/626 files) is exactly ten zero counts plus the 16-byte
//   trailer.  NOTE this file size ALSO fits "eight tables + a 24-byte trailer", and because the
//   last two tables are empty in the entire stock corpus the two readings emit identical bytes on
//   every stock file -- ablation A1 SURVIVES.  The engine is the only witness; see
//   MESHLIST_LAYOUTS.md section 5.
//
// Record layouts are consumed from our notes (the sibling type shares
// CGMeshData / CGRenderParams / CGVertexBufferData / CGIndexBufferData) and re-verified here by
// CGMeshListResource::GetMeshRuntimeData and
// CGMesh::Initialize.

#include "echo/codecs/meshlist_resource.hpp"

#include <algorithm>
#include <array>
#include <cstring>

namespace echo::codecs {
namespace {

constexpr std::size_t kStrideMesh = 152;
constexpr std::size_t kStrideDraw = 112;
constexpr std::size_t kStrideVertexBuffer = 336;
constexpr std::size_t kStrideIndexBuffer = 16;
constexpr std::size_t kStrideU32 = 4;
constexpr std::size_t kStrideVertexFace = 16;
constexpr std::size_t kStrideNorTanShared = 24;
constexpr std::size_t kVertexFormatBytes = 296;
constexpr std::size_t kVertexFormatMaxElements = 36;
constexpr std::size_t kTrailerBytes = 16;

std::uint32_t rd32(const std::vector<std::uint8_t>& b, std::size_t at) {
    std::uint32_t v = 0;
    std::memcpy(&v, b.data() + at, 4);
    return v;
}

std::uint64_t rd64(const std::vector<std::uint8_t>& b, std::size_t at) {
    std::uint64_t v = 0;
    std::memcpy(&v, b.data() + at, 8);
    return v;
}

float rdf(const std::vector<std::uint8_t>& b, std::size_t at) {
    float v = 0.0f;
    std::memcpy(&v, b.data() + at, 4);
    return v;
}

// CGVertexFormat::BytesUsed(type, components).
std::uint32_t bytes_used(std::uint8_t type, std::uint8_t n) {
    if (type < 2) return n;
    if (type <= 6) return static_cast<std::uint32_t>(2 * n);
    if (type == 7) return 4;
    if (type == 8) return static_cast<std::uint32_t>(4 * n);
    if (type == 9 || type == 10) return 4;
    return 0;
}

struct Extent {
    std::uint64_t offset;
    std::uint64_t size;
};

}  // namespace

std::uint32_t MeshListVertexBuffer::vertex_size(std::uint32_t stream) const noexcept {
    std::uint32_t best = 0;
    for (const MeshListVertexElement& e : elements) {
        if (e.stream != stream) continue;
        const std::uint32_t end = static_cast<std::uint32_t>(e.offset) + e.bytes;
        if (end > best) best = end;
    }
    return best;
}

const MeshListVertexElement* MeshListVertexBuffer::find(MeshListUsage usage,
                                                        std::uint8_t index) const noexcept {
    for (const MeshListVertexElement& e : elements) {
        if (e.usage == static_cast<std::uint8_t>(usage) && e.usage_index == index) return &e;
    }
    return nullptr;
}

bool MeshListVertexBuffer::skinned() const noexcept {
    return find(MeshListUsage::BlendIndices) != nullptr &&
           find(MeshListUsage::BlendWeight) != nullptr;
}

std::vector<model::BackdropPiece> hide_meshlist_pieces(std::vector<std::uint8_t>& header, const MeshListResource& decoded,
                                                std::span<const model::BackdropPiece> pieces) {
    std::vector<model::BackdropPiece> unmatched;
    for (const model::BackdropPiece& piece : pieces) {
        bool matched = false;
        if (piece.mesh_row < decoded.meshes.size()) {
            const MeshListRow& m = decoded.meshes[piece.mesh_row];
            for (std::uint32_t d = m.draw_first; d < m.draw_first + m.draw_count && d < decoded.draws.size(); ++d) {
                if (decoded.draws[d].first_index != piece.first_index) continue;
                const std::size_t at = decoded.draws_offset + static_cast<std::size_t>(d) * kStrideDraw + 80;
                if (at + 4 > header.size()) continue;
                std::memset(header.data() + at, 0, 4);
                matched = true;
            }
        }
        if (!matched) unmatched.push_back(piece);
    }
    return unmatched;
}

std::vector<model::BackdropPiece> delete_meshlist_pieces(std::vector<std::uint8_t>& header, std::vector<std::uint8_t>& gpu,
                                                  const MeshListResource& decoded, std::span<const model::BackdropPiece> pieces) {
    std::vector<model::BackdropPiece> unmatched = hide_meshlist_pieces(header, decoded, pieces);
    for (const model::BackdropPiece& piece : pieces) {
        if (std::ranges::binary_search(unmatched, piece) || piece.mesh_row >= decoded.meshes.size()) continue;
        const MeshListRow& m = decoded.meshes[piece.mesh_row];
        if (m.index_buffer >= decoded.index_buffers.size()) continue;
        const MeshListIndexBuffer& ib = decoded.index_buffers[m.index_buffer];
        for (std::uint32_t d = m.draw_first; d < m.draw_first + m.draw_count && d < decoded.draws.size(); ++d) {
            const MeshListDraw& draw = decoded.draws[d];
            if (draw.first_index != piece.first_index) continue;
            const std::size_t begin = static_cast<std::size_t>(ib.gpu_offset) + static_cast<std::size_t>(draw.first_index) * ib.index_stride;
            const std::size_t bytes = static_cast<std::size_t>(draw.index_count) * ib.index_stride;
            if (begin + bytes <= gpu.size()) std::memset(gpu.data() + begin, 0, bytes);
        }
    }
    return unmatched;
}

std::vector<std::array<Vec3, 3>> meshlist_piece_triangles(const MeshListReader& reader,
                                                          std::span<const model::BackdropPiece> pieces) {
    const MeshListResource& decoded = reader.resource();
    std::vector<std::array<Vec3, 3>> out;
    for (const model::BackdropPiece& piece : pieces) {
        if (piece.mesh_row >= decoded.meshes.size()) continue;
        const std::vector<float> positions = reader.positions(piece.mesh_row);
        const std::vector<std::uint32_t> indices = reader.indices(piece.mesh_row);
        const std::size_t vertices = positions.size() / 3;
        const auto vertex = [&](std::uint32_t i) {
            return Vec3{positions[std::size_t{i} * 3], positions[std::size_t{i} * 3 + 1], positions[std::size_t{i} * 3 + 2]};
        };
        for (const std::uint32_t d : decoded.distinct_draws(piece.mesh_row)) {
            const MeshListDraw& draw = decoded.draws[d];
            if (draw.first_index != piece.first_index || draw.prim_type != 4) continue;
            const std::size_t end = std::min(indices.size(), std::size_t{draw.first_index} + draw.index_count);
            for (std::size_t i = draw.first_index; i + 3 <= end; i += 3) {
                if (indices[i] >= vertices || indices[i + 1] >= vertices || indices[i + 2] >= vertices) continue;
                out.push_back({vertex(indices[i]), vertex(indices[i + 1]), vertex(indices[i + 2])});
            }
        }
    }
    return out;
}

std::vector<std::uint32_t> MeshListResource::distinct_draws(std::uint32_t mesh_row) const {
    std::vector<std::uint32_t> out;
    if (mesh_row >= meshes.size()) return out;
    const MeshListRow& m = meshes[mesh_row];
    std::vector<std::array<std::uint32_t, 4>> seen;
    for (std::uint32_t d = m.draw_first; d < m.draw_first + m.draw_count; ++d) {
        if (d >= draws.size()) break;
        const MeshListDraw& p = draws[d];
        const std::array<std::uint32_t, 4> key{p.first_vertex, p.vertex_count, p.first_index,
                                               p.index_count};
        if (std::find(seen.begin(), seen.end(), key) != seen.end()) continue;
        seen.push_back(key);
        out.push_back(d);
    }
    return out;
}

bool MeshListReader::decode(const std::vector<std::uint8_t>& header,
                            const std::vector<std::uint8_t>& gpu,
                            std::string& error) {
    res_ = MeshListResource{};
    gpu_ = gpu;
    header_closed_ = false;
    gpu_closed_ = false;

    std::size_t cur = 0;
    const std::size_t n = header.size();

    auto take = [&](const char* what, std::size_t stride, std::uint32_t& count) -> bool {
        if (cur + 4 > n) {
            error = std::string("truncated before the count of ") + what;
            return false;
        }
        count = rd32(header, cur);
        cur += 4;
        // The alignment step is a no-op for a fresh CGMeshListData (alignment 0); see the header
        // comment.  Nothing is skipped here, and the EOF check below is what proves it.
        const std::size_t need = static_cast<std::size_t>(count) * stride;
        if (need / std::max<std::size_t>(stride, 1) != count || cur + need > n) {
            error = std::string("truncated inside ") + what;
            return false;
        }
        return true;
    };

    // slot 0 -- CGMeshData
    std::uint32_t count = 0;
    if (!take("meshes", kStrideMesh, count)) return false;
    res_.meshes_offset = cur;
    res_.meshes.resize(count);
    for (std::uint32_t i = 0; i < count; ++i) {
        const std::size_t p = cur + static_cast<std::size_t>(i) * kStrideMesh;
        MeshListRow& m = res_.meshes[i];
        m.vertex_buffer = rd32(header, p + 24);
        m.index_buffer = rd32(header, p + 28);
        m.draw_first = rd32(header, p + 52);
        m.draw_count = rd32(header, p + 56);
        for (int k = 0; k < 3; ++k) m.aabb_min[k] = rdf(header, p + 60 + 4 * static_cast<std::size_t>(k));
        for (int k = 0; k < 3; ++k) m.aabb_max[k] = rdf(header, p + 72 + 4 * static_cast<std::size_t>(k));
        for (int k = 0; k < 4; ++k) m.sphere[k] = rdf(header, p + 84 + 4 * static_cast<std::size_t>(k));
        m.flags = rd32(header, p + 100);
        m.scene_set_mask = rd32(header, p + 128);
        m.lightmap_page = rd32(header, p + 132);
        m.lightmap_set = rd32(header, p + 136);
    }
    cur += static_cast<std::size_t>(count) * kStrideMesh;

    // slot 1 -- CGRenderParams
    if (!take("renderparams", kStrideDraw, count)) return false;
    res_.draws_offset = cur;
    res_.draws.resize(count);
    for (std::uint32_t i = 0; i < count; ++i) {
        const std::size_t p = cur + static_cast<std::size_t>(i) * kStrideDraw;
        MeshListDraw& d = res_.draws[i];
        d.material_index = rd32(header, p + 40);
        d.shaderset_index = rd32(header, p + 44);
        for (int k = 0; k < 4; ++k)
            d.shaderset_extra[k] = rd32(header, p + 48 + 4 * static_cast<std::size_t>(k));
        d.prim_type = rd32(header, p + 64);
        d.first_vertex = rd32(header, p + 68);
        d.vertex_count = rd32(header, p + 72);
        d.first_index = rd32(header, p + 76);
        d.index_count = rd32(header, p + 80);
        d.sort_priority = static_cast<std::int32_t>(rd32(header, p + 88));
    }
    cur += static_cast<std::size_t>(count) * kStrideDraw;

    auto read_vertex_buffers = [&](const char* what,
                                   std::vector<MeshListVertexBuffer>& out) -> bool {
        std::uint32_t c = 0;
        if (!take(what, kStrideVertexBuffer, c)) return false;
        out.resize(c);
        for (std::uint32_t i = 0; i < c; ++i) {
            const std::size_t p = cur + static_cast<std::size_t>(i) * kStrideVertexBuffer;
            MeshListVertexBuffer& v = out[i];
            const std::uint64_t nelem = rd64(header, p + 288);
            if (nelem > kVertexFormatMaxElements) {
                error = "vertex format declares too many elements";
                return false;
            }
            v.elements.resize(static_cast<std::size_t>(nelem));
            for (std::size_t e = 0; e < v.elements.size(); ++e) {
                const std::uint8_t* b = header.data() + p + 8 * e;
                MeshListVertexElement& el = v.elements[e];
                el.usage = b[0];
                el.offset = b[1];
                el.type = b[2];
                el.components = b[3];
                el.usage_index = b[4];
                el.bytes = b[5];
                el.stream = b[6];
                el.step = b[7];
                if (bytes_used(el.type, el.components) != el.bytes) {
                    error = "vertex element byte width disagrees with BytesUsed(type, components)";
                    return false;
                }
            }
            v.gpu_offset = rd32(header, p + kVertexFormatBytes);
            for (int k = 0; k < 4; ++k)
                v.stream_offset[k] = rd32(header, p + 300 + 4 * static_cast<std::size_t>(k));
            for (int k = 0; k < 4; ++k)
                v.stream_vertices[k] = rd32(header, p + 316 + 4 * static_cast<std::size_t>(k));
            v.vertex_count = rd32(header, p + 332);
        }
        cur += static_cast<std::size_t>(c) * kStrideVertexBuffer;
        return true;
    };

    auto read_index_buffers = [&](const char* what,
                                  std::vector<MeshListIndexBuffer>& out) -> bool {
        std::uint32_t c = 0;
        if (!take(what, kStrideIndexBuffer, c)) return false;
        out.resize(c);
        for (std::uint32_t i = 0; i < c; ++i) {
            const std::size_t p = cur + static_cast<std::size_t>(i) * kStrideIndexBuffer;
            MeshListIndexBuffer& b = out[i];
            b.gpu_offset = rd32(header, p);
            b.index_count = rd32(header, p + 4);
            b.index_stride = rd32(header, p + 8);
            b.reserved = rd32(header, p + 12);
        }
        cur += static_cast<std::size_t>(c) * kStrideIndexBuffer;
        return true;
    };

    std::vector<MeshListVertexBuffer> morph_vb;
    std::vector<MeshListIndexBuffer> morph_ib;
    if (!read_vertex_buffers("vertexbuffers", res_.vertex_buffers)) return false;
    if (!read_vertex_buffers("morphvertexbuffers", morph_vb)) return false;
    if (!read_index_buffers("morphindexbuffers", morph_ib)) return false;
    if (!read_index_buffers("indexbuffers", res_.index_buffers)) return false;

    // slot 6 -- CTable<unsigned int>, the LOD child indices.  Empty on 626/626 stock files.
    std::vector<std::uint32_t> lod_child;
    if (!take("lodchildindices", kStrideU32, count)) return false;
    lod_child.resize(count);
    for (std::uint32_t i = 0; i < count; ++i)
        lod_child[i] = rd32(header, cur + 4 * static_cast<std::size_t>(i));
    cur += static_cast<std::size_t>(count) * kStrideU32;

    // slot 7 -- CTable<unsigned int>, the per-mesh CONSTANT-BUFFER index.
    if (!take("cbufferindices", kStrideU32, count)) return false;
    res_.cbuffer_indices.resize(count);
    for (std::uint32_t i = 0; i < count; ++i)
        res_.cbuffer_indices[i] = rd32(header, cur + 4 * static_cast<std::size_t>(i));
    cur += static_cast<std::size_t>(count) * kStrideU32;

    // slots 8 and 9 -- CGVertexFaceBufferData (16 B) and CGNormalTangentSharedBufferData (24 B).
    // Empty on 626/626 stock files; their strides are the engine's alone.
    std::uint32_t vface_count = 0;
    if (!take("vertexfacebuffers", kStrideVertexFace, vface_count)) return false;
    std::vector<Extent> vface;
    for (std::uint32_t i = 0; i < vface_count; ++i) {
        const std::size_t p = cur + static_cast<std::size_t>(i) * kStrideVertexFace;
        vface.push_back({rd32(header, p),
                         static_cast<std::uint64_t>(rd32(header, p + 4)) * rd32(header, p + 8)});
    }
    cur += static_cast<std::size_t>(vface_count) * kStrideVertexFace;

    std::uint32_t nortan_count = 0;
    if (!take("nortanshared", kStrideNorTanShared, nortan_count)) return false;
    std::vector<Extent> nortan;
    for (std::uint32_t i = 0; i < nortan_count; ++i) {
        const std::size_t p = cur + static_cast<std::size_t>(i) * kStrideNorTanShared;
        const std::uint32_t rows = rd32(header, p + 4);
        if (rows == 0) continue;  // Attach SKIPS a row whose [+4] is zero
        nortan.push_back({rd32(header, p), static_cast<std::uint64_t>(rows) * rd32(header, p + 8)});
    }
    cur += static_cast<std::size_t>(nortan_count) * kStrideNorTanShared;

    if (cur + kTrailerBytes > n) {
        error = "truncated inside the trailer";
        return false;
    }
    res_.cbuffer_count = rd32(header, cur);
    res_.cbuffer_gpu_offset = rd32(header, cur + 4);
    res_.gpu_size = rd64(header, cur + 8);
    cur += kTrailerBytes;

    header_closed_ = (cur == n);
    if (!header_closed_) {
        error = "the header walk did not land on EOF";
        return false;
    }

    if (res_.gpu_size != gpu.size()) {
        error = "the trailer's GPU byte count does not match the GPU stream";
        return false;
    }

    // Every byte region CGMeshListResource::Attach maps out of the sidecar, in offset order.  They
    // must lie inside the blob and must not overlap.
    std::vector<Extent> ex;
    for (const MeshListVertexBuffer& v : res_.vertex_buffers) {
        std::uint64_t total = 0;
        for (std::uint32_t s = 0; s < 4; ++s)
            total += static_cast<std::uint64_t>(v.vertex_size(s)) * v.stream_vertices[s];
        ex.push_back({v.gpu_offset, total});
    }
    for (const MeshListIndexBuffer& b : res_.index_buffers)
        ex.push_back({b.gpu_offset, static_cast<std::uint64_t>(b.index_count) * b.index_stride});
    for (const MeshListVertexBuffer& v : morph_vb)
        ex.push_back({v.gpu_offset,
                      static_cast<std::uint64_t>(v.vertex_size(0)) * v.vertex_count});
    for (const MeshListIndexBuffer& b : morph_ib)
        ex.push_back({b.gpu_offset, static_cast<std::uint64_t>(b.index_count) * b.index_stride});
    for (const Extent& e : vface) ex.push_back(e);
    for (const Extent& e : nortan) ex.push_back(e);
    if (res_.cbuffer_count)
        ex.push_back({res_.cbuffer_gpu_offset, 16ull * res_.cbuffer_count});

    std::sort(ex.begin(), ex.end(),
              [](const Extent& a, const Extent& b) { return a.offset < b.offset; });
    std::uint64_t at = 0;
    for (const Extent& e : ex) {
        if (e.offset < at) {
            error = "two GPU buffers overlap";
            return false;
        }
        if (e.offset + e.size > gpu.size()) {
            error = "a GPU buffer runs past the end of the GPU stream";
            return false;
        }
        at = e.offset + e.size;
    }
    gpu_closed_ = true;

    for (std::size_t i = 0; i < res_.meshes.size(); ++i) {
        const MeshListRow& m = res_.meshes[i];
        if (m.vertex_buffer >= res_.vertex_buffers.size() ||
            m.index_buffer >= res_.index_buffers.size()) {
            error = "a mesh row names a buffer that does not exist";
            return false;
        }
        if (static_cast<std::size_t>(m.draw_first) + m.draw_count > res_.draws.size()) {
            error = "a mesh row's draw range runs past the renderparams table";
            return false;
        }
    }
    return true;
}

std::vector<float> MeshListReader::read_float_stream(std::uint32_t mesh_row, MeshListUsage usage,
                                                     std::uint8_t index,
                                                     std::uint32_t want) const {
    std::vector<float> out;
    if (mesh_row >= res_.meshes.size()) return out;
    const MeshListVertexBuffer& v = res_.vertex_buffers[res_.meshes[mesh_row].vertex_buffer];
    const MeshListVertexElement* e = v.find(usage, index);
    if (!e) return out;
    const std::uint32_t stride = v.vertex_size(e->stream);
    const std::uint32_t count = v.stream_vertices[e->stream];
    if (stride == 0 || count == 0) return out;
    const std::uint64_t base =
        static_cast<std::uint64_t>(v.gpu_offset) + v.stream_offset[e->stream];
    const std::uint32_t comps = std::min<std::uint32_t>(want, e->components);
    out.resize(static_cast<std::size_t>(count) * comps);
    for (std::uint32_t i = 0; i < count; ++i) {
        const std::uint64_t p = base + static_cast<std::uint64_t>(i) * stride + e->offset;
        if (p + e->bytes > gpu_.size()) return {};
        for (std::uint32_t c = 0; c < comps; ++c) {
            float value = 0.0f;
            if (e->type == static_cast<std::uint8_t>(MeshListCompType::Float32)) {
                std::memcpy(&value, gpu_.data() + p + 4ull * c, 4);
            } else if (e->type == static_cast<std::uint8_t>(MeshListCompType::Snorm16)) {
                std::int16_t raw = 0;
                std::memcpy(&raw, gpu_.data() + p + 2ull * c, 2);
                value = std::max(raw / 32767.0f, -1.0f);
            } else if (e->type == static_cast<std::uint8_t>(MeshListCompType::Unorm16)) {
                std::uint16_t raw = 0;
                std::memcpy(&raw, gpu_.data() + p + 2ull * c, 2);
                value = raw / 65535.0f;
            } else if (e->type == static_cast<std::uint8_t>(MeshListCompType::Unorm8)) {
                value = gpu_[static_cast<std::size_t>(p) + c] / 255.0f;
            } else if (e->type == static_cast<std::uint8_t>(MeshListCompType::Uint8)) {
                value = static_cast<float>(gpu_[static_cast<std::size_t>(p) + c]);
            } else {
                return {};
            }
            out[static_cast<std::size_t>(i) * comps + c] = value;
        }
    }
    return out;
}

std::vector<float> MeshListReader::positions(std::uint32_t mesh_row) const {
    return read_float_stream(mesh_row, MeshListUsage::Position, 0, 3);
}

std::vector<float> MeshListReader::normals(std::uint32_t mesh_row) const {
    return read_float_stream(mesh_row, MeshListUsage::Normal, 0, 3);
}

std::vector<float> MeshListReader::texcoords(std::uint32_t mesh_row, std::uint8_t index) const {
    return read_float_stream(mesh_row, MeshListUsage::TexCoord, index, 2);
}

std::vector<float> MeshListReader::tangents(std::uint32_t mesh_row) const {
    return read_float_stream(mesh_row, MeshListUsage::Tangent, 0, 4);
}

std::vector<std::uint32_t> MeshListReader::colours(std::uint32_t mesh_row, std::uint8_t set) const {
    std::vector<std::uint32_t> out;
    if (mesh_row >= res_.meshes.size()) return out;
    const MeshListVertexBuffer& v = res_.vertex_buffers[res_.meshes[mesh_row].vertex_buffer];
    const MeshListVertexElement* e = v.find(MeshListUsage::Color, set);
    if (!e || e->type != static_cast<std::uint8_t>(MeshListCompType::Unorm8) || e->components != 4) return out;
    const std::uint32_t stride = v.vertex_size(e->stream);
    const std::uint32_t count = v.stream_vertices[e->stream];
    if (stride == 0 || count == 0) return out;
    const std::uint64_t base = static_cast<std::uint64_t>(v.gpu_offset) + v.stream_offset[e->stream] + e->offset;
    out.resize(count);
    for (std::uint32_t i = 0; i < count; ++i) {
        const std::uint64_t p = base + static_cast<std::uint64_t>(i) * stride;
        if (p + 4 > gpu_.size()) return {};
        std::memcpy(&out[i], gpu_.data() + p, 4);
    }
    return out;
}

std::vector<float> MeshListReader::blend_weights(std::uint32_t mesh_row) const {
    return read_float_stream(mesh_row, MeshListUsage::BlendWeight, 0, 4);
}

std::vector<std::uint8_t> MeshListReader::blend_indices(std::uint32_t mesh_row) const {
    std::vector<std::uint8_t> out;
    if (mesh_row >= res_.meshes.size()) return out;
    const MeshListVertexBuffer& v = res_.vertex_buffers[res_.meshes[mesh_row].vertex_buffer];
    const MeshListVertexElement* e = v.find(MeshListUsage::BlendIndices);
    if (!e) return out;
    const std::uint32_t stride = v.vertex_size(e->stream);
    const std::uint32_t count = v.stream_vertices[e->stream];
    if (stride == 0 || count == 0) return out;
    const std::uint64_t base =
        static_cast<std::uint64_t>(v.gpu_offset) + v.stream_offset[e->stream];
    out.resize(static_cast<std::size_t>(count) * e->components);
    for (std::uint32_t i = 0; i < count; ++i) {
        const std::uint64_t p = base + static_cast<std::uint64_t>(i) * stride + e->offset;
        if (p + e->bytes > gpu_.size()) return {};
        for (std::uint32_t c = 0; c < e->components; ++c)
            out[static_cast<std::size_t>(i) * e->components + c] =
                gpu_[static_cast<std::size_t>(p) + c];
    }
    return out;
}

std::vector<std::uint32_t> MeshListReader::indices(std::uint32_t mesh_row) const {
    std::vector<std::uint32_t> out;
    if (mesh_row >= res_.meshes.size()) return out;
    const MeshListIndexBuffer& b = res_.index_buffers[res_.meshes[mesh_row].index_buffer];
    if (b.index_stride != 1 && b.index_stride != 2 && b.index_stride != 4) return out;
    out.resize(b.index_count);
    for (std::uint32_t i = 0; i < b.index_count; ++i) {
        const std::uint64_t p =
            static_cast<std::uint64_t>(b.gpu_offset) + static_cast<std::uint64_t>(i) * b.index_stride;
        if (p + b.index_stride > gpu_.size()) return {};
        std::uint32_t v = 0;
        std::memcpy(&v, gpu_.data() + p, b.index_stride);
        out[i] = v;
    }
    return out;
}

}  // namespace echo::codecs
