#include "echo/codecs/mesh_resource.hpp"

#include <algorithm>
#include <cstring>
#include <limits>

// Every constant below was read out of libr15, from the function that does the
// work, never from a name. The derivation and its measured proof are in recon/mesh_layouts/.
//
//   CGInstancedModelResource::Attach(SResourceAttachContext&)
//       Attach(..., 888) -> SGInstancedModelData::Inspect -> the EOF assert
//       (cbinarystreaminspectorattach.h:399, "Attach size (%llu) doesn't match stream size (%llu)").
//   SGInstancedModelData::Inspect<CPointerFixupInspector>
//   CGMeshListData::Inspect<CPointerFixupInspector>
//       together they name all fifteen tables and their element TYPES.
//   CGInstancedModelResource::Attach(SGInstancedModelData&, CMemStream&)
//       the GPU-side arithmetic: buffer size = sum over streams of VertexSize(s) * count(s),
//       gpu pointer = blob + CGVertexBufferData+296, index buffer at CGIndexBufferData+0.
//   CGInstancedModelResource::GetMeshRuntimeData
//   CGMesh::Initialize(const SGMeshInit&)
//       mesh+52 is the FIRST renderparams row and mesh+56 the COUNT (it is the loop bound), and
//       `*(u32*)(ib + 4) / 3` is the triangle count -- so CGIndexBufferData+4 is an INDEX COUNT.
//   CGInstancedModel::Initialize
//       mesh+60/+72 are min/max (they are min/max-folded into the model bounds) and mesh+84 is a
//       CSphere.
//   CGVertexFormat::VertexSize / AppendElement / BytesUsed

namespace echo::codecs {
namespace {

constexpr std::size_t kHeaderSize = 888;
constexpr std::size_t kDescSize = 56;
constexpr std::size_t kDescCount = 48;      // count field inside a 56-byte CTable descriptor
constexpr std::size_t kDescSize_ = 8;       // byte size field
constexpr std::size_t kDescAlign = 24;
constexpr std::size_t kDescCapacity = 40;
constexpr std::size_t kVertexFormatBytes = 296;
constexpr std::size_t kMaxFormatElements = 36;

struct SlotSpec {
    const char* name;
    std::size_t desc_offset;
    std::size_t stride;
    std::size_t align_floor;
};

// Stride and floor are the engine's own `N * count` and `if (align <= N) align = N`:
//   CGMeshData 152/8 [26209036], CGRenderParams 112/8 [26209492], CGVertexBufferData 336/8
//   [26209948], CGIndexBufferData 16/4 [26210404], unsigned int 4/4 [21977352],
//   CGVertexFaceBufferData 16/4 [26210852], CGNormalTangentSharedBufferData 24/4 [26211300],
//   SGMeshShaderSet 24/8 [26211756], SGInstancedModelLODData 24/4 [26212212],
//   SGInstancedModelTexOverride 16/8 [26212668], CSymbol64 and u64 8/8.
// Seven of these tables are EMPTY in all 1,892 stock files, so `size / capacity` cannot size them
// and the engine is the only source. SGInstancedModelTexOverride is 16, not 40.
constexpr SlotSpec kSlots[] = {
    {"meshes", 0, 152, 8},
    {"renderparams", 56, 112, 8},
    {"vertexbuffers", 112, 336, 8},
    {"morphvertexbuffers", 168, 336, 8},
    {"morphindexbuffers", 224, 16, 4},
    {"indexbuffers", 280, 16, 4},
    {"lodchildindices", 336, 4, 4},
    {"cbufferindices", 392, 4, 4},
    {"vertexfacebuffers", 448, 16, 4},
    {"nortanshared", 504, 24, 4},
    {"materialnames", 576, 8, 8},
    {"meshshadersets", 632, 24, 8},
    {"lodtiers", 688, 24, 4},
    {"texoverrides", 744, 16, 8},
    {"u64table", 800, 8, 8},
};
constexpr std::size_t kSlotCount = sizeof(kSlots) / sizeof(kSlots[0]);

std::uint32_t rd_u32(std::span<const std::uint8_t> b, std::size_t off) noexcept {
    std::uint32_t v = 0;
    std::memcpy(&v, b.data() + off, sizeof(v));
    return v;
}

std::uint64_t rd_u64(std::span<const std::uint8_t> b, std::size_t off) noexcept {
    std::uint64_t v = 0;
    std::memcpy(&v, b.data() + off, sizeof(v));
    return v;
}

float rd_f32(std::span<const std::uint8_t> b, std::size_t off) noexcept {
    float v = 0.0f;
    std::memcpy(&v, b.data() + off, sizeof(v));
    return v;
}

std::size_t align_up(std::size_t cursor, std::size_t alignment) noexcept {
    if (alignment <= 1) return cursor;
    const std::size_t rem = cursor % alignment;
    return rem == 0 ? cursor : cursor + (alignment - rem);
}

// CGVertexFormat::BytesUsed.
std::uint32_t bytes_used(std::uint8_t type, std::uint8_t components) noexcept {
    if (type < 2) return components;
    if (type <= 6) return 2u * components;
    if (type == 7) return 4;
    if (type == 8) return 4u * components;
    if (type == 9 || type == 10) return 4;
    return 0;
}

}  // namespace

std::uint32_t MeshVertexBuffer::vertex_size(std::uint32_t stream) const noexcept {
    std::uint32_t best = 0;
    for (const MeshVertexElement& e : elements) {
        if (e.stream != stream) continue;
        const std::uint32_t end = std::uint32_t{e.offset} + std::uint32_t{e.bytes};
        if (end > best) best = end;
    }
    return best;
}

const MeshVertexElement* MeshVertexBuffer::find(MeshUsage usage, std::uint8_t index) const noexcept {
    for (const MeshVertexElement& e : elements) {
        if (e.usage == static_cast<std::uint8_t>(usage) && e.usage_index == index) return &e;
    }
    return nullptr;
}

std::vector<std::uint32_t> MeshResource::rows_for_distance(float distance_metres) const {
    std::vector<std::uint32_t> rows;
    const MeshLodTier* chosen = nullptr;
    for (const MeshLodTier& t : lod_tiers) {
        if (t.row_span == 0) continue;                 // an empty tier carries first_row 0xFFFF
        if (chosen == nullptr) chosen = &t;            // fallback: the first populated tier
        if (distance_metres >= t.near0 && distance_metres < t.far1) {
            chosen = &t;
            break;
        }
    }
    if (chosen == nullptr) {
        rows.reserve(meshes.size());
        for (std::uint32_t i = 0; i < meshes.size(); ++i) rows.push_back(i);
        return rows;
    }
    rows.reserve(chosen->row_span);
    for (std::uint32_t i = 0; i < chosen->row_span; ++i) rows.push_back(chosen->first_row + i);
    return rows;
}

bool MeshResourceReader::decode(std::span<const std::uint8_t> header,
                                std::span<const std::uint8_t> gpu,
                                std::string& error) {
    return decode(header, gpu, false, error);
}

bool MeshResourceReader::decode_header(std::span<const std::uint8_t> header, std::string& error) {
    return decode(header, {}, true, error);
}

bool MeshResourceReader::decode(std::span<const std::uint8_t> header,
                                std::span<const std::uint8_t> gpu,
                                bool header_only,
                                std::string& error) {
    res_ = MeshResource{};
    gpu_ = {};
    error.clear();

    auto fail = [&error](const char* what) {
        error = what;
        return false;
    };

    if (header.size() < kHeaderSize) return fail("file is shorter than the 888-byte header");

    struct Desc {
        std::uint64_t size, capacity, count;
        std::uint32_t alignment;
    };
    Desc descs[kSlotCount]{};
    for (std::size_t i = 0; i < kSlotCount; ++i) {
        const std::size_t base = kSlots[i].desc_offset;
        if (rd_u64(header, base) != 0 || rd_u64(header, base + 16) != 0)
            return fail("a table descriptor holds a pointer");
        descs[i].size = rd_u64(header, base + kDescSize_);
        descs[i].alignment = rd_u32(header, base + kDescAlign);
        descs[i].capacity = rd_u64(header, base + kDescCapacity);
        descs[i].count = rd_u64(header, base + kDescCount);
        if (descs[i].capacity < descs[i].count) return fail("descriptor capacity below its count");
        if (descs[i].capacity != 0) {
            // LAW D1: `size` is the memory-block size, so it divides CAPACITY, never count.
            if (descs[i].size % descs[i].capacity != 0) return fail("descriptor size is not a multiple of its capacity");
            if (descs[i].size / descs[i].capacity != kSlots[i].stride)
                return fail("a table's element stride is not the one the layout states");
        } else if (descs[i].size != 0 || descs[i].count != 0) {
            return fail("descriptor with zero capacity carries a size or a count");
        }
    }

    const std::uint64_t gpu_size = rd_u64(header, 568);
    if (!header_only && gpu_size != gpu.size()) return fail("the header's GPU size does not match the GPU stream");

    // Walk the payloads in descriptor order. LAW D2: an EMPTY table consumes nothing and aligns
    // nothing -- every InspectTable body returns before the align step when count == 0.
    std::size_t cursor = kHeaderSize;
    std::size_t offsets[kSlotCount]{};
    for (std::size_t i = 0; i < kSlotCount; ++i) {
        if (descs[i].count == 0) continue;
        const std::size_t a = std::max<std::size_t>(descs[i].alignment, kSlots[i].align_floor);
        const std::size_t stop = align_up(cursor, a);
        for (std::size_t k = cursor; k < stop; ++k) {
            if (header[k] != 0) return fail("inter-table alignment fill is not zero");
        }
        cursor = stop;
        offsets[i] = cursor;
        const std::size_t span = static_cast<std::size_t>(descs[i].count) * kSlots[i].stride;
        if (cursor + span > header.size()) return fail("a table runs past the end of the file");
        cursor += span;
    }
    if (cursor != header.size()) return fail("the header walk did not land on EOF");

    // --- meshes ---------------------------------------------------------
    res_.meshes.resize(static_cast<std::size_t>(descs[0].count));
    for (std::size_t i = 0; i < res_.meshes.size(); ++i) {
        const std::size_t o = offsets[0] + i * 152;
        MeshRow& m = res_.meshes[i];
        m.vertex_buffer = rd_u32(header, o + 24);
        m.index_buffer = rd_u32(header, o + 28);
        m.draw_first = rd_u32(header, o + 52);
        m.draw_count = rd_u32(header, o + 56);
        for (int k = 0; k < 3; ++k) m.aabb_min[k] = rd_f32(header, o + 60 + 4 * static_cast<std::size_t>(k));
        for (int k = 0; k < 3; ++k) m.aabb_max[k] = rd_f32(header, o + 72 + 4 * static_cast<std::size_t>(k));
        for (int k = 0; k < 4; ++k) m.sphere[k] = rd_f32(header, o + 84 + 4 * static_cast<std::size_t>(k));
        m.flags = rd_u32(header, o + 100);
    }

    // --- draws ----------------------------------------------------------
    res_.draws.resize(static_cast<std::size_t>(descs[1].count));
    for (std::size_t i = 0; i < res_.draws.size(); ++i) {
        const std::size_t o = offsets[1] + i * 112;
        MeshDraw& d = res_.draws[i];
        d.material_index = rd_u32(header, o + 40);
        d.shaderset_index = rd_u32(header, o + 44);
        for (int k = 0; k < 4; ++k) d.shaderset_extra[k] = rd_u32(header, o + 48 + 4 * static_cast<std::size_t>(k));
        d.prim_type = rd_u32(header, o + 64);
        d.first_vertex = rd_u32(header, o + 68);
        d.vertex_count = rd_u32(header, o + 72);
        d.first_index = rd_u32(header, o + 76);
        d.index_count = rd_u32(header, o + 80);
    }

    // --- vertex buffers -------------------------------------------------
    res_.vertex_buffers.resize(static_cast<std::size_t>(descs[2].count));
    for (std::size_t i = 0; i < res_.vertex_buffers.size(); ++i) {
        const std::size_t o = offsets[2] + i * 336;
        MeshVertexBuffer& v = res_.vertex_buffers[i];
        const std::uint64_t n = rd_u64(header, o + 288);
        if (n > kMaxFormatElements) return fail("vertex format declares more than 36 elements");
        v.elements.resize(static_cast<std::size_t>(n));
        for (std::size_t e = 0; e < v.elements.size(); ++e) {
            const std::uint8_t* p = header.data() + o + 8 * e;
            MeshVertexElement& el = v.elements[e];
            el.usage = p[0];
            el.offset = p[1];
            el.type = p[2];
            el.components = p[3];
            el.usage_index = p[4];
            el.bytes = p[5];
            el.stream = p[6];
            el.step = p[7];
            if (bytes_used(el.type, el.components) != el.bytes)
                return fail("vertex element byte width disagrees with CGVertexFormat::BytesUsed");
        }
        v.gpu_offset = rd_u32(header, o + kVertexFormatBytes);
        for (int k = 0; k < 4; ++k) v.stream_offset[k] = rd_u32(header, o + 300 + 4 * static_cast<std::size_t>(k));
        for (int k = 0; k < 4; ++k) v.stream_vertices[k] = rd_u32(header, o + 316 + 4 * static_cast<std::size_t>(k));
        v.vertex_count = rd_u32(header, o + 332);
    }

    // --- index buffers --------------------------------------------------
    res_.index_buffers.resize(static_cast<std::size_t>(descs[5].count));
    for (std::size_t i = 0; i < res_.index_buffers.size(); ++i) {
        const std::size_t o = offsets[5] + i * 16;
        MeshIndexBuffer& b = res_.index_buffers[i];
        b.gpu_offset = rd_u32(header, o + 0);
        b.index_count = rd_u32(header, o + 4);
        b.index_stride = rd_u32(header, o + 8);
        b.reserved = rd_u32(header, o + 12);
        if (b.index_stride != 2 && b.index_stride != 4) return fail("index stride is neither 2 nor 4");
    }

    // --- material names, LOD tiers --------------------------------------
    res_.material_names.resize(static_cast<std::size_t>(descs[10].count));
    for (std::size_t i = 0; i < res_.material_names.size(); ++i)
        res_.material_names[i] = rd_u64(header, offsets[10] + i * 8);

    res_.lod_tiers.resize(static_cast<std::size_t>(descs[12].count));
    for (std::size_t i = 0; i < res_.lod_tiers.size(); ++i) {
        const std::size_t o = offsets[12] + i * 24;
        MeshLodTier& t = res_.lod_tiers[i];
        t.first_row = rd_u32(header, o + 0);
        t.row_span = rd_u32(header, o + 4);
        t.near0 = rd_f32(header, o + 8);
        t.near1 = rd_f32(header, o + 12);
        t.far0 = rd_f32(header, o + 16);
        t.far1 = rd_f32(header, o + 20);
    }

    // --- cross-table validation; a wrong index here is a wrong triangle later ---
    for (const MeshRow& m : res_.meshes) {
        if (m.vertex_buffer >= res_.vertex_buffers.size()) return fail("mesh names a vertex buffer that does not exist");
        if (m.index_buffer >= res_.index_buffers.size()) return fail("mesh names an index buffer that does not exist");
        if (static_cast<std::size_t>(m.draw_first) + m.draw_count > res_.draws.size())
            return fail("mesh's draw range runs past the renderparams table");
        const MeshVertexBuffer& v = res_.vertex_buffers[m.vertex_buffer];
        const MeshIndexBuffer& b = res_.index_buffers[m.index_buffer];
        std::uint64_t total = 0;
        for (std::uint32_t s = 0; s < 4; ++s)
            total += std::uint64_t{v.vertex_size(s)} * v.stream_vertices[s];
        if (std::uint64_t{v.gpu_offset} + total > gpu_size) return fail("a vertex buffer runs past the GPU blob");
        if (std::uint64_t{b.gpu_offset} + std::uint64_t{b.index_count} * b.index_stride > gpu_size)
            return fail("an index buffer runs past the GPU blob");
        for (std::uint32_t r = m.draw_first; r < m.draw_first + m.draw_count; ++r) {
            const MeshDraw& d = res_.draws[r];
            if (std::uint64_t{d.first_index} + d.index_count > b.index_count)
                return fail("a draw's index range runs past its index buffer");
            if (std::uint64_t{d.first_vertex} + d.vertex_count > v.vertex_count)
                return fail("a draw's vertex range runs past its vertex buffer");
        }
    }

    gpu_ = gpu;
    return true;
}

std::vector<float> MeshResourceReader::positions(std::uint32_t mesh_row) const {
    std::vector<float> out;
    if (mesh_row >= res_.meshes.size()) return out;
    const MeshRow& m = res_.meshes[mesh_row];
    const MeshVertexBuffer& v = res_.vertex_buffers[m.vertex_buffer];
    const MeshVertexElement* e = v.find(MeshUsage::Position, 0);
    if (e == nullptr) return out;
    if (e->type != static_cast<std::uint8_t>(MeshCompType::Float32) || e->components != 3) return out;
    const std::uint32_t stride = v.vertex_size(e->stream);
    if (stride == 0) return out;
    const std::size_t base =
        std::size_t{v.gpu_offset} + v.stream_offset[e->stream] + e->offset;
    out.resize(std::size_t{v.vertex_count} * 3);
    for (std::uint32_t i = 0; i < v.vertex_count; ++i) {
        const std::size_t o = base + std::size_t{i} * stride;
        if (o + 12 > gpu_.size()) { out.clear(); return out; }
        std::memcpy(out.data() + std::size_t{i} * 3, gpu_.data() + o, 12);
    }
    return out;
}

std::vector<float> MeshResourceReader::normals(std::uint32_t mesh_row) const {
    std::vector<float> out;
    if (mesh_row >= res_.meshes.size()) return out;
    const MeshRow& m = res_.meshes[mesh_row];
    const MeshVertexBuffer& v = res_.vertex_buffers[m.vertex_buffer];
    const MeshVertexElement* e = v.find(MeshUsage::Normal, 0);
    if (e == nullptr) return out;
    if (e->type != static_cast<std::uint8_t>(MeshCompType::Snorm16) || e->components < 3) return out;
    const std::uint32_t stride = v.vertex_size(e->stream);
    if (stride == 0) return out;
    const std::size_t base = std::size_t{v.gpu_offset} + v.stream_offset[e->stream] + e->offset;
    out.resize(std::size_t{v.vertex_count} * 3);
    for (std::uint32_t i = 0; i < v.vertex_count; ++i) {
        const std::size_t o = base + std::size_t{i} * stride;
        if (o + 6 > gpu_.size()) { out.clear(); return out; }
        for (int k = 0; k < 3; ++k) {
            std::int16_t raw = 0;
            std::memcpy(&raw, gpu_.data() + o + 2 * static_cast<std::size_t>(k), 2);
            out[std::size_t{i} * 3 + static_cast<std::size_t>(k)] =
                std::max(-1.0f, static_cast<float>(raw) / 32767.0f);
        }
    }
    return out;
}

std::vector<float> MeshResourceReader::tangents(std::uint32_t mesh_row) const {
    std::vector<float> out;
    if (mesh_row >= res_.meshes.size()) return out;
    const MeshRow& m = res_.meshes[mesh_row];
    const MeshVertexBuffer& v = res_.vertex_buffers[m.vertex_buffer];
    const MeshVertexElement* e = v.find(MeshUsage::Tangent, 0);
    if (e == nullptr) return out;
    if (e->type != static_cast<std::uint8_t>(MeshCompType::Snorm16) || e->components < 4) return out;
    const std::uint32_t stride = v.vertex_size(e->stream);
    if (stride == 0) return out;
    const std::size_t base = std::size_t{v.gpu_offset} + v.stream_offset[e->stream] + e->offset;
    out.resize(std::size_t{v.vertex_count} * 4);
    for (std::uint32_t i = 0; i < v.vertex_count; ++i) {
        const std::size_t o = base + std::size_t{i} * stride;
        if (o + 8 > gpu_.size()) { out.clear(); return out; }
        for (int k = 0; k < 4; ++k) {
            std::int16_t raw = 0;
            std::memcpy(&raw, gpu_.data() + o + 2 * static_cast<std::size_t>(k), 2);
            out[std::size_t{i} * 4 + static_cast<std::size_t>(k)] =
                std::max(-1.0f, static_cast<float>(raw) / 32767.0f);
        }
    }
    return out;
}

std::vector<float> MeshResourceReader::texcoords(std::uint32_t mesh_row, std::uint8_t set) const {
    std::vector<float> out;
    if (mesh_row >= res_.meshes.size()) return out;
    const MeshRow& m = res_.meshes[mesh_row];
    const MeshVertexBuffer& v = res_.vertex_buffers[m.vertex_buffer];
    const MeshVertexElement* e = v.find(MeshUsage::TexCoord, set);
    if (e == nullptr || e->components < 2) return out;
    const std::uint32_t stride = v.vertex_size(e->stream);
    if (stride == 0) return out;
    const std::size_t base = std::size_t{v.gpu_offset} + v.stream_offset[e->stream] + e->offset;
    out.resize(std::size_t{v.vertex_count} * 2);
    for (std::uint32_t i = 0; i < v.vertex_count; ++i) {
        const std::size_t o = base + std::size_t{i} * stride;
        if (o + e->bytes > gpu_.size()) { out.clear(); return out; }
        if (e->type == static_cast<std::uint8_t>(MeshCompType::Float32)) {
            std::memcpy(out.data() + std::size_t{i} * 2, gpu_.data() + o, 8);
        } else if (e->type == static_cast<std::uint8_t>(MeshCompType::Unorm16)) {
            for (int k = 0; k < 2; ++k) {
                std::uint16_t raw = 0;
                std::memcpy(&raw, gpu_.data() + o + 2 * static_cast<std::size_t>(k), 2);
                out[std::size_t{i} * 2 + static_cast<std::size_t>(k)] =
                    static_cast<float>(raw) / 65535.0f;
            }
        } else {
            out.clear();
            return out;
        }
    }
    return out;
}

std::vector<std::uint32_t> MeshResourceReader::colours(std::uint32_t mesh_row, std::uint8_t set) const {
    std::vector<std::uint32_t> out;
    if (mesh_row >= res_.meshes.size()) return out;
    const MeshRow& m = res_.meshes[mesh_row];
    const MeshVertexBuffer& v = res_.vertex_buffers[m.vertex_buffer];
    const MeshVertexElement* e = v.find(MeshUsage::Color, set);
    if (e == nullptr || e->type != static_cast<std::uint8_t>(MeshCompType::Unorm8)
        || e->components != 4) {
        return out;
    }
    const std::uint32_t stride = v.vertex_size(e->stream);
    if (stride == 0) return out;
    const std::size_t base = std::size_t{v.gpu_offset} + v.stream_offset[e->stream] + e->offset;
    out.resize(v.vertex_count);
    for (std::uint32_t i = 0; i < v.vertex_count; ++i) {
        const std::size_t o = base + std::size_t{i} * stride;
        if (o + 4 > gpu_.size()) { out.clear(); return out; }
        std::memcpy(&out[i], gpu_.data() + o, 4);
    }
    return out;
}

std::vector<std::uint32_t> MeshResourceReader::indices(std::uint32_t mesh_row) const {
    std::vector<std::uint32_t> out;
    if (mesh_row >= res_.meshes.size()) return out;
    const MeshIndexBuffer& b = res_.index_buffers[res_.meshes[mesh_row].index_buffer];
    const std::size_t span = std::size_t{b.index_count} * b.index_stride;
    if (std::size_t{b.gpu_offset} + span > gpu_.size()) return out;
    out.resize(b.index_count);
    for (std::uint32_t i = 0; i < b.index_count; ++i) {
        const std::size_t o = std::size_t{b.gpu_offset} + std::size_t{i} * b.index_stride;
        if (b.index_stride == 2) {
            std::uint16_t raw = 0;
            std::memcpy(&raw, gpu_.data() + o, 2);
            out[i] = raw;
        } else {
            std::memcpy(&out[i], gpu_.data() + o, 4);
        }
    }
    return out;
}

}  // namespace echo::codecs
