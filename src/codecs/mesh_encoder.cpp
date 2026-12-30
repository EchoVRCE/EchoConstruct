#include <echo/codecs/mesh_encoder.hpp>

#include <algorithm>
#include <cmath>
#include <bit>
#include <cstring>
#include <format>
#include <string>

namespace echo::codecs {
namespace {

// ★ THE SECOND COPY OF THE SLOT TABLE, AND IT IS DECLARED AS SUCH. Identical to the one in
//   mesh_resource.cpp, which this packet may not edit. The oracle asserts the walk this table
//   produces agrees with the shared decoder's on every stock file, so the duplication is CHECKED
//   rather than trusted -- but one table in one file is the right end state.
struct SlotSpec {
    std::string_view name;
    std::size_t      desc_offset;
    std::size_t      stride;
    std::size_t      align_floor;
};

constexpr std::size_t kHeaderSize = 888;
constexpr std::size_t kGpuSizeOffset = 568;
constexpr std::size_t kVertexFormatBytes = 296;
constexpr std::size_t kMeshRowCountOffset = 856;
constexpr std::uint64_t kNoLightMap = kModelNoLightMap;
constexpr std::size_t kShaderSetRowMaterial = 20;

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

// The slots the shared decoder turns into model objects.
constexpr std::size_t kSlotMeshes = 0;
constexpr std::size_t kSlotDraws = 1;
constexpr std::size_t kSlotVertexBuffers = 2;
constexpr std::size_t kSlotIndexBuffers = 5;
constexpr std::size_t kSlotMaterialNames = 10;
constexpr std::size_t kSlotShaderSets = 11;
constexpr std::size_t kDrawMaterial = 40;
constexpr std::size_t kSlotLodTiers = 12;
constexpr std::size_t kSlotMeshBits = 14;

constexpr std::size_t kDrawShaderSet = 44;
constexpr std::size_t kMeshComputeOutput = 32;
constexpr std::size_t kMeshHashWords[] = {0, 8, 16};
constexpr std::size_t kVertexFormatSlots = 36;
constexpr std::size_t kVertexElementCount = 288;
// The descriptor shape of the u64table on 1,892/1,892 stock models: capacity 32 whatever the count.
constexpr std::uint64_t kMeshBitsCapacity = 32;

// An imported mesh row carries the flags of the modal stock class (2,296/3,879 rows, and the mode
// among single-mesh rows with the imported vertex format), and the words stock's rows of that class
// carry. mesh_encoder_tests checks these against the corpus.
constexpr std::uint32_t kImportedMeshFlags = 0x40821;
constexpr std::pair<std::size_t, std::uint32_t> kImportedMeshClassWords[] = {{128, 1}, {132, 0xFFFFFFFFu}, {136, 0xFFFFFFFFu}};
constexpr std::pair<std::size_t, std::uint32_t> kImportedDrawClassWords[] = {{84, 0x2108}, {88, 0}, {92, 0}};
// The dynamic class (DynamicInstancing): mesh flag 0x08 in place of 0x20 (every stock dynamic row has
// 0x08 and no 0x20, every static row the reverse), draw word 84 0x3008 on every dynamic draw (0x2108
// on every static one), and header +880 1 on every dynamic model (0 on every static one).
constexpr std::uint32_t kDynamicMeshFlags = (kImportedMeshFlags & ~0x20u) | 0x08u;
constexpr std::pair<std::size_t, std::uint32_t> kDynamicDrawClassWords[] = {{84, 0x3008}, {88, 0}, {92, 0}};
constexpr std::size_t kDynamicClassOffset = 880;
constexpr std::size_t kShaderSetRowSymbol = 8;
constexpr std::size_t kShaderSetRowElement = 16;

#include "stock_model_words.inc"

// The row words the shared decoder's model writes; everything else in a mesh or draw row is residue.
bool row_word_modelled(std::size_t slot, std::size_t offset) noexcept {
    if (slot == kSlotMeshes) return offset == 24 || offset == 28 || (offset >= 52 && offset < 104);
    return offset >= 40 && offset < 84;
}

bool slot_is_modelled(std::size_t slot) noexcept {
    return slot == kSlotMeshes || slot == kSlotDraws || slot == kSlotVertexBuffers
           || slot == kSlotIndexBuffers || slot == kSlotMaterialNames || slot == kSlotLodTiers;
}

// Descriptor field offsets inside one 56-byte CTable descriptor.
constexpr std::size_t kDescPtr0 = 0;
constexpr std::size_t kDescSize = 8;
constexpr std::size_t kDescPtr1 = 16;
constexpr std::size_t kDescAlign = 24;
constexpr std::size_t kDescWord28 = 28;
constexpr std::size_t kDescWord32 = 32;
constexpr std::size_t kDescCapacity = 40;
constexpr std::size_t kDescCount = 48;

Diagnostic blocking(std::string code, std::string message) {
    Diagnostic d;
    d.severity = Severity::Blocking;
    d.code = std::move(code);
    d.message = std::move(message);
    d.subject = "CGInstancedModelResourceWin10";
    return d;
}

template <class T>
Result<T> refuse(std::string code, std::string message) {
    return Result<T>(std::vector<Diagnostic>{blocking(std::move(code), std::move(message))});
}

std::size_t align_up(std::size_t cursor, std::size_t alignment) noexcept {
    if (alignment <= 1) return cursor;
    const std::size_t rem = cursor % alignment;
    return rem == 0 ? cursor : cursor + (alignment - rem);
}

std::uint32_t rd_u32(std::span<const std::uint8_t> b, std::size_t off) noexcept {
    std::uint32_t v = 0;
    std::memcpy(&v, b.data() + off, sizeof v);
    return v;
}
std::uint64_t rd_u64(std::span<const std::uint8_t> b, std::size_t off) noexcept {
    std::uint64_t v = 0;
    std::memcpy(&v, b.data() + off, sizeof v);
    return v;
}
void wr_u32(std::vector<std::uint8_t>& b, std::size_t off, std::uint32_t v) noexcept {
    std::memcpy(b.data() + off, &v, sizeof v);
}
void wr_u64(std::vector<std::uint8_t>& b, std::size_t off, std::uint64_t v) noexcept {
    std::memcpy(b.data() + off, &v, sizeof v);
}
void wr_f32(std::vector<std::uint8_t>& b, std::size_t off, float v) noexcept {
    std::memcpy(b.data() + off, &v, sizeof v);
}

void carry(MeshImage& img, std::size_t offset, std::uint64_t value, std::size_t bytes) {
    for (std::size_t i = 0; i < bytes; ++i) {
        const auto byte = static_cast<std::uint8_t>(value >> (8 * i));
        if (byte != 0) img.header_residue.emplace_back(static_cast<std::uint32_t>(offset + i), byte);
    }
}

std::uint64_t fnv1a64(std::span<const std::uint8_t> bytes, std::uint64_t seed) noexcept {
    std::uint64_t h = seed;
    for (std::uint8_t b : bytes) {
        h ^= b;
        h *= 0x100000001B3ull;
    }
    return h;
}

void cover(std::vector<std::uint8_t>& mask, std::size_t off, std::size_t len) noexcept {
    if (off >= mask.size()) return;
    const std::size_t end = std::min(mask.size(), off + len);
    for (std::size_t i = off; i < end; ++i) mask[i] = 1;
}

// The walk, shared by the placement query, the coverage map and the encoder, so the three cannot
// disagree with each other.
bool walk_counts(std::span<const std::size_t> counts, std::span<const std::uint32_t> alignments,
                 std::size_t limit, std::vector<std::size_t>& offsets, std::size_t& total,
                 std::string& error) {
    offsets.assign(kSlotCount, 0);
    std::size_t cursor = kHeaderSize;
    for (std::size_t i = 0; i < kSlotCount; ++i) {
        if (counts[i] == 0) continue;
        const std::size_t a = std::max<std::size_t>(alignments[i], kSlots[i].align_floor);
        cursor = align_up(cursor, a);
        offsets[i] = cursor;
        const std::size_t span = counts[i] * kSlots[i].stride;
        if (limit != 0 && cursor + span > limit) {
            error = "a table runs past the end of the file";
            return false;
        }
        cursor += span;
    }
    total = cursor;
    return true;
}

bool walk(std::span<const std::uint8_t> header, std::vector<MeshTablePlacement>& out,
          std::string& error) {
    out.clear();
    if (header.size() < kHeaderSize) {
        error = "file is shorter than the 888-byte header";
        return false;
    }
    std::size_t counts[kSlotCount]{};
    std::uint32_t alignments[kSlotCount]{};
    for (std::size_t i = 0; i < kSlotCount; ++i) {
        counts[i] = static_cast<std::size_t>(rd_u64(header, kSlots[i].desc_offset + kDescCount));
        alignments[i] = rd_u32(header, kSlots[i].desc_offset + kDescAlign);
    }
    std::vector<std::size_t> offsets;
    std::size_t total = 0;
    if (!walk_counts(counts, alignments, header.size(), offsets, total, error)) return false;
    if (total != header.size()) {
        error = "the header walk did not land on EOF";
        return false;
    }
    for (std::size_t i = 0; i < kSlotCount; ++i) {
        MeshTablePlacement p;
        p.name = kSlots[i].name;
        p.desc_offset = kSlots[i].desc_offset;
        p.payload_offset = offsets[i];
        p.count = counts[i];
        p.stride = kSlots[i].stride;
        p.align_floor = kSlots[i].align_floor;
        out.push_back(p);
    }
    return true;
}

// The GPU extent one vertex buffer occupies: the furthest byte any of its four streams reaches.
// Taking `sum of stream sizes` instead would silently drop the gap between two streams.
std::size_t vertex_buffer_extent(const MeshVertexBuffer& v) noexcept {
    std::size_t extent = 0;
    for (std::uint32_t s = 0; s < 4; ++s) {
        const std::size_t span =
            static_cast<std::size_t>(v.vertex_size(s)) * v.stream_vertices[s];
        if (span == 0) continue;
        extent = std::max(extent, static_cast<std::size_t>(v.stream_offset[s]) + span);
    }
    return extent;
}

std::size_t index_buffer_extent(const MeshIndexBuffer& b) noexcept {
    return static_cast<std::size_t>(b.index_count) * b.index_stride;
}

}  // namespace

Result<std::vector<MeshTablePlacement>> mesh_table_placements(std::span<const std::uint8_t> header) {
    std::vector<MeshTablePlacement> out;
    std::string error;
    if (!walk(header, out, error)) {
        return refuse<std::vector<MeshTablePlacement>>("MESH.WALK", error);
    }
    return Result<std::vector<MeshTablePlacement>>(std::move(out));
}

Result<ModelLoadFacts> model_load_facts(std::span<const std::uint8_t> header) {
    std::vector<MeshTablePlacement> tables;
    std::string error;
    if (!walk(header, tables, error)) return refuse<ModelLoadFacts>("MESH.WALK", error);

    ModelLoadFacts facts;
    facts.lightmap = rd_u64(header, kMeshRowCountOffset + 8);
    const MeshTablePlacement& names = tables[kSlotMaterialNames];
    for (std::size_t i = 0; i < names.count; ++i) facts.materials.push_back(rd_u64(header, names.payload_offset + i * names.stride));
    const MeshTablePlacement& draws = tables[kSlotDraws];
    const MeshTablePlacement& shadersets = tables[kSlotShaderSets];
    facts.draws = draws.count;
    facts.shadersets = shadersets.count;
    facts.dynamic_instanced = rd_u32(header, kDynamicClassOffset) == 1;
    for (std::size_t r = 0; r < shadersets.count; ++r) {
        const std::size_t row = shadersets.payload_offset + r * shadersets.stride;
        facts.shaderset_rows.emplace_back(rd_u64(header, row), rd_u32(header, row + kShaderSetRowElement));
    }
    for (std::size_t d = 0; d < draws.count; ++d) {
        const std::uint32_t material = rd_u32(header, draws.payload_offset + d * draws.stride + kDrawMaterial);
        if (material >= facts.materials.size()) {
            return refuse<ModelLoadFacts>("MESH.LOAD.DRAW_MATERIAL", "draw " + std::to_string(d) + " names material "
                                          + std::to_string(material) + " of " + std::to_string(facts.materials.size()));
        }
    }
    for (std::size_t r = 0; r < shadersets.count; ++r) {
        const std::uint32_t material = rd_u32(header, shadersets.payload_offset + r * shadersets.stride + kShaderSetRowMaterial);
        if (material >= facts.materials.size()) {
            return refuse<ModelLoadFacts>("MESH.LOAD.SHADERSET_MATERIAL", "shaderset row " + std::to_string(r) + " names material "
                                          + std::to_string(material) + " of " + std::to_string(facts.materials.size()));
        }
        facts.shaderset_materials.push_back(material);
    }

    const MeshTablePlacement& meshes = tables[kSlotMeshes];
    const MeshTablePlacement& bits = tables[kSlotMeshBits];
    const std::size_t bit_words = (meshes.count + 63) / 64;
    if (bits.count != bit_words) {
        return refuse<ModelLoadFacts>("MESH.LOAD.MESH_BITS", "the u64 table at +800 holds " + std::to_string(bits.count) + " words for "
                                      + std::to_string(meshes.count) + " meshes; the per-model init reads word mesh/64 for every mesh"
                                      " and stock ships ceil(meshes/64)");
    }
    for (std::size_t d = 0; d < draws.count; ++d) {
        const std::uint32_t row = rd_u32(header, draws.payload_offset + d * draws.stride + kDrawShaderSet);
        if (row >= shadersets.count) {
            return refuse<ModelLoadFacts>("MESH.LOAD.DRAW_SHADERSET", "draw " + std::to_string(d) + " names shaderset row "
                                          + std::to_string(row) + " of " + std::to_string(shadersets.count));
        }
    }
    for (std::size_t m = 0; m < meshes.count; ++m) {
        const std::size_t o = meshes.payload_offset + m * meshes.stride;
        const std::uint32_t compute_output = rd_u32(header, o + kMeshComputeOutput);
        if (compute_output != 0xFFFFFFFFu) {
            return refuse<ModelLoadFacts>("MESH.LOAD.MESH_COMPUTE_OUTPUT", "mesh " + std::to_string(m) + " +32 is "
                                          + std::to_string(compute_output)
                                          + "; anything but -1 sends it down the compute vertex-output path no stock model takes");
        }
        for (std::size_t w : kMeshHashWords) {
            if (rd_u64(header, o + w) == 0) {
                return refuse<ModelLoadFacts>("MESH.LOAD.MESH_HASH", "mesh " + std::to_string(m) + " hash word +" + std::to_string(w)
                                              + " is zero, which no stock mesh row carries");
            }
        }
    }
    for (const StockRowWordSet& set : kStockWordSets) {
        const MeshTablePlacement& t = tables[set.slot];
        for (std::size_t r = 0; r < t.count; ++r) {
            const std::uint32_t v = rd_u32(header, t.payload_offset + r * t.stride + set.offset);
            if (!std::binary_search(set.values.begin(), set.values.end(), v)) {
                const bool mesh = set.slot == kSlotMeshes;
                return refuse<ModelLoadFacts>(mesh ? "MESH.LOAD.MESH_WORD" : "MESH.LOAD.DRAW_WORD",
                                              std::string(mesh ? "mesh " : "draw ") + std::to_string(r) + " +" + std::to_string(set.offset)
                                              + " is " + std::to_string(v) + ", a value no stock " + (mesh ? "mesh row" : "draw")
                                              + " carries there");
            }
        }
    }
    const MeshTablePlacement& formats = tables[kSlotVertexBuffers];
    for (std::size_t v = 0; v < formats.count; ++v) {
        const std::size_t o = formats.payload_offset + v * formats.stride;
        const std::size_t elements = static_cast<std::size_t>(std::min<std::uint64_t>(rd_u64(header, o + kVertexElementCount), kVertexFormatSlots));
        for (std::size_t e = elements; e < kVertexFormatSlots; ++e) {
            if (rd_u64(header, o + 8 * e) != kVertexFormatFiller) {
                return refuse<ModelLoadFacts>("MESH.LOAD.VERTEX_FORMAT_FILLER", "vertex format " + std::to_string(v) + " slot "
                                              + std::to_string(e) + " is past its " + std::to_string(elements)
                                              + " elements and is not stock's filler");
            }
        }
    }
    return Result<ModelLoadFacts>(std::move(facts));
}

std::span<const StockRowWordSet> stock_row_word_sets() { return kStockWordSets;
}

std::vector<std::uint8_t> mesh_header_coverage(std::span<const std::uint8_t> header) {
    std::vector<std::uint8_t> mask(header.size(), 0);
    std::vector<MeshTablePlacement> tables;
    std::string error;
    if (!walk(header, tables, error)) return mask;

    for (const MeshTablePlacement& t : tables) {
        cover(mask, t.desc_offset + kDescPtr0, 8);
        cover(mask, t.desc_offset + kDescSize, 8);
        cover(mask, t.desc_offset + kDescPtr1, 8);
        cover(mask, t.desc_offset + kDescAlign, 4);
        cover(mask, t.desc_offset + kDescWord28, 4);
        cover(mask, t.desc_offset + kDescWord32, 8);
        cover(mask, t.desc_offset + kDescCapacity, 8);
        cover(mask, t.desc_offset + kDescCount, 8);
    }
    cover(mask, kGpuSizeOffset, 8);

    for (std::size_t i = 0; i < tables[kSlotMeshes].count; ++i) {
        const std::size_t o = tables[kSlotMeshes].payload_offset + i * 152;
        cover(mask, o + 24, 8);
        cover(mask, o + 52, 8);
        // ★ +60..+99, FORTY bytes: aabb_min[3] @60, aabb_max[3] @72, sphere[4] @84. This read 36
        //   and stopped at +95, leaving sphere[3] -- the bounding radius, a field `author_mesh_
        //   resource` WRITES -- marked unmodelled on 3,879/3,879 mesh rows. The consequence was not
        //   a wrong byte on a round-trip (the field re-emits what the residue was carrying) but a
        //   blind spot in the guard: MESH.AUTHOR.RESIDUE_OVERWRITTEN consults this same map, so an
        //   authoring edit that moved the radius silently discarded the residue byte under it on
        //   200 of 200 files that carry one there.
        cover(mask, o + 60, 40);
        cover(mask, o + 100, 4);
    }
    for (std::size_t i = 0; i < tables[kSlotDraws].count; ++i) {
        const std::size_t o = tables[kSlotDraws].payload_offset + i * 112;
        cover(mask, o + 40, 44);
    }
    for (std::size_t i = 0; i < tables[kSlotVertexBuffers].count; ++i) {
        const std::size_t o = tables[kSlotVertexBuffers].payload_offset + i * 336;
        const std::size_t elements = static_cast<std::size_t>(rd_u64(header, o + 288));
        cover(mask, o, std::min<std::size_t>(elements, 36) * 8);
        cover(mask, o + 288, 8);
        cover(mask, o + kVertexFormatBytes, 40);
    }
    for (std::size_t i = 0; i < tables[kSlotIndexBuffers].count; ++i) {
        cover(mask, tables[kSlotIndexBuffers].payload_offset + i * 16, 16);
    }
    cover(mask, tables[kSlotMaterialNames].payload_offset, tables[kSlotMaterialNames].count * 8);
    cover(mask, tables[kSlotLodTiers].payload_offset, tables[kSlotLodTiers].count * 24);
    // The tables the shared decoder does not turn into model objects are still MODELLED here, as
    // their own rows: count from the descriptor, stride from the engine's allocation arithmetic.
    // Counting them as residue instead would report a byte-perfect encoder as barely modelling
    // anything, and would put a LOCKED-layout table in the same bucket as an unexplained byte.
    for (std::size_t i = 0; i < kSlotCount; ++i) {
        if (slot_is_modelled(i) || tables[i].count == 0) continue;
        cover(mask, tables[i].payload_offset, tables[i].count * tables[i].stride);
    }
    return mask;
}

Result<MeshImage> decode_mesh_image(std::span<const std::uint8_t> header,
                                    std::span<const std::uint8_t> gpu) {
    // ★ THE MAPPED FIELDS COME FROM THE ONE DECODER. This function reads only what
    //   `MeshResourceReader` does not retain, so there is no second reading of any field that has
    //   one -- which is what stops the duplicated slot table above from becoming a real fork.
    MeshResourceReader reader;
    std::string error;
    if (!reader.decode(header, gpu, error)) return refuse<MeshImage>("MESH.DECODE", error);

    MeshImage img;
    img.resource = reader.resource();
    img.gpu_size = rd_u64(header, kGpuSizeOffset);

    std::vector<MeshTablePlacement> tables;
    if (!walk(header, tables, error)) return refuse<MeshImage>("MESH.WALK", error);

    img.tables.resize(kSlotCount);
    for (std::size_t i = 0; i < kSlotCount; ++i) {
        const std::size_t d = kSlots[i].desc_offset;
        img.tables[i].size = rd_u64(header, d + kDescSize);
        img.tables[i].capacity = rd_u64(header, d + kDescCapacity);
        img.tables[i].count = rd_u64(header, d + kDescCount);
        img.tables[i].alignment = rd_u32(header, d + kDescAlign);
        img.tables[i].word28 = rd_u32(header, d + kDescWord28);
        img.tables[i].word32 = rd_u64(header, d + kDescWord32);
    }

    // ★★ THE TABLES THE SHARED DECODER DROPS ARE KEPT AS ROWS. An earlier revision REFUSED them,
    //    on the decoder's note that seven tables are empty corpus-wide -- and the refusal fired on
    //    200 of 200 files, because `meshshadersets` is populated on every one of them and
    //    `MeshResource` has no member for it. Dropping it is correct for the renderer (it reads the
    //    level's shaderset override) and fatal for a re-author, so the rows travel here.
    img.raw_tables.resize(kSlotCount);
    for (std::size_t i = 0; i < kSlotCount; ++i) {
        if (slot_is_modelled(i) || tables[i].count == 0) continue;
        const std::size_t span = tables[i].count * tables[i].stride;
        const std::size_t base = tables[i].payload_offset;
        if (base + span > header.size()) {
            return refuse<MeshImage>("MESH.TABLE_RANGE",
                                     "table '" + std::string(kSlots[i].name)
                                         + "' runs past the end of the file");
        }
        img.raw_tables[i].assign(header.begin() + static_cast<std::ptrdiff_t>(base),
                                 header.begin() + static_cast<std::ptrdiff_t>(base + span));
    }

    const std::vector<std::uint8_t> mask = mesh_header_coverage(header);
    for (std::size_t i = 0; i < header.size(); ++i) {
        // Only the NON-ZERO uncovered bytes are carried: the encoder's buffer starts zeroed, so a
        // byte absent from the residue is zero BY CONSTRUCTION rather than by assumption.
        if (mask[i] == 0 && header[i] != 0) {
            img.header_residue.emplace_back(static_cast<std::uint32_t>(i), header[i]);
        }
    }

    std::vector<std::uint8_t> gpu_mask(gpu.size(), 0);
    img.vertex_streams.resize(img.resource.vertex_buffers.size());
    for (std::size_t i = 0; i < img.resource.vertex_buffers.size(); ++i) {
        const MeshVertexBuffer& v = img.resource.vertex_buffers[i];
        const std::size_t extent = vertex_buffer_extent(v);
        const std::size_t base = v.gpu_offset;
        if (base + extent > gpu.size()) {
            return refuse<MeshImage>("MESH.GPU_RANGE", "a vertex buffer runs past the GPU stream");
        }
        img.vertex_streams[i].assign(gpu.begin() + static_cast<std::ptrdiff_t>(base),
                                     gpu.begin() + static_cast<std::ptrdiff_t>(base + extent));
        cover(gpu_mask, base, extent);
    }
    img.index_streams.resize(img.resource.index_buffers.size());
    for (std::size_t i = 0; i < img.resource.index_buffers.size(); ++i) {
        const MeshIndexBuffer& b = img.resource.index_buffers[i];
        const std::size_t extent = index_buffer_extent(b);
        const std::size_t base = b.gpu_offset;
        if (base + extent > gpu.size()) {
            return refuse<MeshImage>("MESH.GPU_RANGE", "an index buffer runs past the GPU stream");
        }
        img.index_streams[i].assign(gpu.begin() + static_cast<std::ptrdiff_t>(base),
                                    gpu.begin() + static_cast<std::ptrdiff_t>(base + extent));
        cover(gpu_mask, base, extent);
    }
    for (std::size_t i = 0; i < gpu.size(); ++i) {
        if (gpu_mask[i] == 0 && gpu[i] != 0) {
            img.gpu_residue.emplace_back(static_cast<std::uint32_t>(i), gpu[i]);
        }
    }
    return Result<MeshImage>(std::move(img));
}

Result<MeshBlobPair> author_mesh_resource(const MeshImage& img) {
    const MeshResource& res = img.resource;
    if (img.tables.size() != kSlotCount) {
        return refuse<MeshBlobPair>("MESH.AUTHOR.TABLES",
                                    "the image declares " + std::to_string(img.tables.size())
                                        + " tables and the layout has "
                                        + std::to_string(kSlotCount));
    }

    // The counts the MODEL implies, checked against the counts the descriptors declare. A
    // descriptor that disagrees with its own rows is the defect this catches before it is written.
    std::size_t counts[kSlotCount]{};
    std::uint32_t alignments[kSlotCount]{};
    for (std::size_t i = 0; i < kSlotCount; ++i) {
        counts[i] = static_cast<std::size_t>(img.tables[i].count);
        alignments[i] = img.tables[i].alignment;
    }
    const std::pair<std::size_t, std::size_t> expected[] = {
        {kSlotMeshes, res.meshes.size()},
        {kSlotDraws, res.draws.size()},
        {kSlotVertexBuffers, res.vertex_buffers.size()},
        {kSlotIndexBuffers, res.index_buffers.size()},
        {kSlotMaterialNames, res.material_names.size()},
        {kSlotLodTiers, res.lod_tiers.size()},
    };
    for (const auto& e : expected) {
        if (counts[e.first] != e.second) {
            return refuse<MeshBlobPair>(
                "MESH.AUTHOR.COUNT_MISMATCH",
                "table '" + std::string(kSlots[e.first].name) + "' declares "
                    + std::to_string(counts[e.first]) + " rows and the model holds "
                    + std::to_string(e.second));
        }
        // LAW D1: `size` is the memory-block size, so it divides CAPACITY, never count.
        const MeshTableMeta& m = img.tables[e.first];
        if (m.capacity < m.count) {
            return refuse<MeshBlobPair>("MESH.AUTHOR.CAPACITY",
                                        "table '" + std::string(kSlots[e.first].name)
                                            + "' has capacity below its count");
        }
        if (m.size != m.capacity * kSlots[e.first].stride) {
            return refuse<MeshBlobPair>(
                "MESH.AUTHOR.SIZE_LAW",
                "table '" + std::string(kSlots[e.first].name) + "' declares size "
                    + std::to_string(m.size) + " where elem_size x capacity is "
                    + std::to_string(m.capacity * kSlots[e.first].stride));
        }
    }

    std::vector<std::size_t> offsets;
    std::size_t total = 0;
    std::string error;
    if (!walk_counts(counts, alignments, 0, offsets, total, error)) {
        return refuse<MeshBlobPair>("MESH.AUTHOR.WALK", error);
    }

    MeshBlobPair out;
    out.header.assign(total, 0);

    // ★★ THE RESIDUE IS THE SEED, AND NOTHING BELOW EVER WRITES ONE OF ITS OFFSETS. This is what
    //    "unmapped bytes are preserved by never being written" means structurally: the residue is
    //    MODEL STATE placed into the buffer first, and every write after this point lands on an
    //    offset the coverage map marks as modelled. The check after the writes proves it rather
    //    than asserting it, so a future field that starts writing over residue fails here instead
    //    of corrupting a file.
    for (const auto& r : img.header_residue) {
        if (r.first >= out.header.size()) {
            return refuse<MeshBlobPair>("MESH.AUTHOR.RESIDUE_RANGE",
                                        "a residue byte lies at offset " + std::to_string(r.first)
                                            + " of a " + std::to_string(out.header.size())
                                            + "-byte header");
        }
        out.header[r.first] = r.second;
    }

    for (std::size_t i = 0; i < kSlotCount; ++i) {
        const std::size_t d = kSlots[i].desc_offset;
        const MeshTableMeta& m = img.tables[i];
        wr_u64(out.header, d + kDescPtr0, 0);
        wr_u64(out.header, d + kDescSize, m.size);
        wr_u64(out.header, d + kDescPtr1, 0);
        wr_u32(out.header, d + kDescAlign, m.alignment);
        wr_u32(out.header, d + kDescWord28, m.word28);
        wr_u64(out.header, d + kDescWord32, m.word32);
        wr_u64(out.header, d + kDescCapacity, m.capacity);
        wr_u64(out.header, d + kDescCount, m.count);
    }
    wr_u64(out.header, kGpuSizeOffset, img.gpu_size);

    for (std::size_t i = 0; i < res.meshes.size(); ++i) {
        const std::size_t o = offsets[kSlotMeshes] + i * 152;
        const MeshRow& m = res.meshes[i];
        wr_u32(out.header, o + 24, m.vertex_buffer);
        wr_u32(out.header, o + 28, m.index_buffer);
        wr_u32(out.header, o + 52, m.draw_first);
        wr_u32(out.header, o + 56, m.draw_count);
        for (std::size_t k = 0; k < 3; ++k) wr_f32(out.header, o + 60 + 4 * k, m.aabb_min[k]);
        for (std::size_t k = 0; k < 3; ++k) wr_f32(out.header, o + 72 + 4 * k, m.aabb_max[k]);
        for (std::size_t k = 0; k < 4; ++k) wr_f32(out.header, o + 84 + 4 * k, m.sphere[k]);
        wr_u32(out.header, o + 100, m.flags);
    }
    for (std::size_t i = 0; i < res.draws.size(); ++i) {
        const std::size_t o = offsets[kSlotDraws] + i * 112;
        const MeshDraw& d = res.draws[i];
        wr_u32(out.header, o + 40, d.material_index);
        wr_u32(out.header, o + 44, d.shaderset_index);
        for (std::size_t k = 0; k < 4; ++k) wr_u32(out.header, o + 48 + 4 * k, d.shaderset_extra[k]);
        wr_u32(out.header, o + 64, d.prim_type);
        wr_u32(out.header, o + 68, d.first_vertex);
        wr_u32(out.header, o + 72, d.vertex_count);
        wr_u32(out.header, o + 76, d.first_index);
        wr_u32(out.header, o + 80, d.index_count);
    }
    for (std::size_t i = 0; i < res.vertex_buffers.size(); ++i) {
        const std::size_t o = offsets[kSlotVertexBuffers] + i * 336;
        const MeshVertexBuffer& v = res.vertex_buffers[i];
        if (v.elements.size() > 36) {
            return refuse<MeshBlobPair>("MESH.AUTHOR.FORMAT",
                                        "a vertex format declares more than 36 elements");
        }
        for (std::size_t e = 0; e < v.elements.size(); ++e) {
            std::uint8_t* p = out.header.data() + o + 8 * e;
            const MeshVertexElement& el = v.elements[e];
            p[0] = el.usage;
            p[1] = el.offset;
            p[2] = el.type;
            p[3] = el.components;
            p[4] = el.usage_index;
            p[5] = el.bytes;
            p[6] = el.stream;
            p[7] = el.step;
        }
        wr_u64(out.header, o + 288, v.elements.size());
        wr_u32(out.header, o + kVertexFormatBytes, v.gpu_offset);
        for (std::size_t k = 0; k < 4; ++k) wr_u32(out.header, o + 300 + 4 * k, v.stream_offset[k]);
        for (std::size_t k = 0; k < 4; ++k) wr_u32(out.header, o + 316 + 4 * k, v.stream_vertices[k]);
        wr_u32(out.header, o + 332, v.vertex_count);
    }
    for (std::size_t i = 0; i < res.index_buffers.size(); ++i) {
        const std::size_t o = offsets[kSlotIndexBuffers] + i * 16;
        const MeshIndexBuffer& b = res.index_buffers[i];
        wr_u32(out.header, o + 0, b.gpu_offset);
        wr_u32(out.header, o + 4, b.index_count);
        wr_u32(out.header, o + 8, b.index_stride);
        wr_u32(out.header, o + 12, b.reserved);
    }
    for (std::size_t i = 0; i < kSlotCount; ++i) {
        if (slot_is_modelled(i) || counts[i] == 0) continue;
        const std::size_t span = counts[i] * kSlots[i].stride;
        if (i >= img.raw_tables.size() || img.raw_tables[i].size() != span) {
            return refuse<MeshBlobPair>(
                "MESH.AUTHOR.RAW_TABLE",
                "table '" + std::string(kSlots[i].name) + "' declares " + std::to_string(counts[i])
                    + " rows (" + std::to_string(span) + " bytes) and the image holds "
                    + std::to_string(i < img.raw_tables.size() ? img.raw_tables[i].size() : 0));
        }
        std::memcpy(out.header.data() + offsets[i], img.raw_tables[i].data(), span);
    }
    for (std::size_t i = 0; i < res.material_names.size(); ++i) {
        wr_u64(out.header, offsets[kSlotMaterialNames] + i * 8, res.material_names[i]);
    }
    for (std::size_t i = 0; i < res.lod_tiers.size(); ++i) {
        const std::size_t o = offsets[kSlotLodTiers] + i * 24;
        const MeshLodTier& t = res.lod_tiers[i];
        wr_u32(out.header, o + 0, t.first_row);
        wr_u32(out.header, o + 4, t.row_span);
        wr_f32(out.header, o + 8, t.near0);
        wr_f32(out.header, o + 12, t.near1);
        wr_f32(out.header, o + 16, t.far0);
        wr_f32(out.header, o + 20, t.far1);
    }

    // The structural half of the residue guarantee: no residue offset may be one the writer above
    // covers. A violation means a field started writing over a byte the model carries.
    const std::vector<std::uint8_t> mask = mesh_header_coverage(out.header);
    for (const auto& r : img.header_residue) {
        if (r.first < mask.size() && mask[r.first] != 0) {
            return refuse<MeshBlobPair>(
                "MESH.AUTHOR.RESIDUE_OVERWRITTEN",
                "header byte " + std::to_string(r.first)
                    + " is carried as residue AND written by a modelled field");
        }
    }

    // ── The GPU stream ──────────────────────────────────────────────────────────────────────────
    out.gpu.assign(static_cast<std::size_t>(img.gpu_size), 0);
    for (const auto& r : img.gpu_residue) {
        if (r.first >= out.gpu.size()) {
            return refuse<MeshBlobPair>("MESH.AUTHOR.RESIDUE_RANGE",
                                        "a GPU residue byte lies past the declared GPU size");
        }
        out.gpu[r.first] = r.second;
    }
    if (img.vertex_streams.size() != res.vertex_buffers.size()
        || img.index_streams.size() != res.index_buffers.size()) {
        return refuse<MeshBlobPair>("MESH.AUTHOR.STREAMS",
                                    "the image holds a different number of buffer streams than "
                                    "buffers");
    }
    for (std::size_t i = 0; i < res.vertex_buffers.size(); ++i) {
        const MeshVertexBuffer& v = res.vertex_buffers[i];
        const std::size_t extent = vertex_buffer_extent(v);
        if (img.vertex_streams[i].size() != extent) {
            return refuse<MeshBlobPair>(
                "MESH.AUTHOR.STREAM_SIZE",
                "vertex buffer " + std::to_string(i) + " holds "
                    + std::to_string(img.vertex_streams[i].size())
                    + " bytes and its format needs " + std::to_string(extent));
        }
        if (static_cast<std::size_t>(v.gpu_offset) + extent > out.gpu.size()) {
            return refuse<MeshBlobPair>("MESH.AUTHOR.GPU_RANGE",
                                        "a vertex buffer runs past the declared GPU size");
        }
        std::memcpy(out.gpu.data() + v.gpu_offset, img.vertex_streams[i].data(), extent);
    }
    for (std::size_t i = 0; i < res.index_buffers.size(); ++i) {
        const MeshIndexBuffer& b = res.index_buffers[i];
        const std::size_t extent = index_buffer_extent(b);
        if (img.index_streams[i].size() != extent) {
            return refuse<MeshBlobPair>(
                "MESH.AUTHOR.STREAM_SIZE",
                "index buffer " + std::to_string(i) + " holds "
                    + std::to_string(img.index_streams[i].size()) + " bytes and its descriptor "
                    "needs " + std::to_string(extent));
        }
        if (static_cast<std::size_t>(b.gpu_offset) + extent > out.gpu.size()) {
            return refuse<MeshBlobPair>("MESH.AUTHOR.GPU_RANGE",
                                        "an index buffer runs past the declared GPU size");
        }
        std::memcpy(out.gpu.data() + b.gpu_offset, img.index_streams[i].data(), extent);
    }
    return Result<MeshBlobPair>(std::move(out));
}

// ── The AUTHORED path ───────────────────────────────────────────────────────────────────────────
namespace {

// ★★★ THE VERTEX FORMAT, RE-CENSUSED WITH `usage_index` AND `offset` IN THE KEY.
//
//     The previous census here keyed on (usage, type, components, bytes, stream) and DROPPED
//     `usage_index` and `offset` -- the two fields that carry the aliasing. With them dropped the
//     histogram cannot distinguish "four texcoord sets sharing eight bytes" from "one texcoord
//     set", so the layout derived from it was a sum of byte widths rather than a reading of the
//     format, and it matched 0 of 3,879 stock buffers. The arithmetic that refutes it was already
//     in the same report: 42,669 elements over 3,879 buffers is ELEVEN elements per buffer, and
//     the layout below has seven.
//
//     Measured over all 3,879 stock vertex buffers in 1,892 files, with all eight packed bytes in
//     the key [mesh_encoder_tests section E]:
//
//       stream 1, the GEOMETRY stream -- ONE distinct layout on 3,879/3,879 (100.0%):
//         POSITION.0      usage 0  type 8 (Float32) x3   12 B  @0
//         PREVPOSITION.0  usage 11 type 8 (Float32) x3   12 B  @0   <- ALIASED onto POSITION
//         NORMAL.0        usage 2  type 5 (Snorm16) x4    8 B  @12
//         TANGENT.0       usage 3  type 5 (Snorm16) x4    8 B  @20  -> stride 28, not 40
//
//       stream 0, the ATTRIBUTE stream -- the modal layout, 2,761/3,879 (71.2%), stride 20:
//         COLOR.1         usage 1  type 1 (Unorm8)  x4    4 B  @0
//         COLOR.0         usage 1  type 1 (Unorm8)  x4    4 B  @4
//         TEXCOORD.0      usage 4  type 8 (Float32) x2    8 B  @8
//         TEXCOORD.1      usage 4  type 8 (Float32) x2    8 B  @8   <- ALIASED onto TEXCOORD.0
//         TEXCOORD.2      usage 4  type 8 (Float32) x2    8 B  @8   <- ALIASED
//         TEXCOORD.3      usage 4  type 8 (Float32) x2    8 B  @8   <- ALIASED
//         TEXCOORD.4      usage 4  type 3 (Unorm16) x2    4 B  @16
//
//     The other three attribute layouts (987 at stride 16, 127 at 28, 4 at 36) differ only in
//     which of the f32 sets are given their own bytes. The 71.2% one is emitted.
//
// ★★★ WHERE THE SECOND UV SET GOES, AND WHY IT IS NOT TEXCOORD1.
//     The four f32 texcoord sets DECLARE THE SAME EIGHT BYTES on 3,879/3,879 buffers under the
//     modal layout, and their decoded contents are byte-identical to TEXCOORD0 on 3,769/3,879
//     (TC1), 3,875/3,879 (TC2) and 3,879/3,879 (TC3) mesh rows. So a lightmap UV written to
//     TEXCOORD1 is not a second UV set at all -- it is the same eight bytes as TEXCOORD0, and
//     whichever of the two was packed last wins.
//     TEXCOORD.4 is the ONE texcoord set that is never aliased: it holds its own four bytes on
//     3,879/3,879 buffers and its content differs from TEXCOORD0 on 3,857/3,879 (99.4%) rows.
//     It is therefore the only slot in this format that can carry a distinct second UV set, and it
//     is where an authored one goes.
//     ★ OPEN, AND NAMED RATHER THAN GUESSED: whether the engine's GI path SAMPLES this element is
//       not settled by the corpus. ENGINE_PRIMER §3.4 puts the per-vertex LIGHTUV (u16 x2,
//       lmUV = u16/65535) in a PER-LEVEL sidecar bucket, 0xDD3FF9850E4EED35, whose 32 file stems
//       are exactly the 32 level stems of CActorDataResourceWin10 -- i.e. lightmap UVs are level
//       content indexed per static INSTANCE, not per mesh asset. Both readings are consistent with
//       every byte measured here. See design/07_IMPORT_AND_DISTRIBUTION.md and the deferred check
//       recorded in tests/evidence/blender/mesh_encoder_report.txt.
constexpr std::uint8_t kUsagePosition = 0;
constexpr std::uint8_t kUsageColor = 1;
constexpr std::uint8_t kUsageNormal = 2;
constexpr std::uint8_t kUsageTangent = 3;
constexpr std::uint8_t kUsageTexCoord = 4;
constexpr std::uint8_t kUsagePrevPosition = 11;
constexpr std::uint8_t kTypeUnorm8 = 1;
constexpr std::uint8_t kTypeUnorm16 = 3;
constexpr std::uint8_t kTypeSnorm16 = 5;
constexpr std::uint8_t kTypeFloat32 = 8;

constexpr std::uint32_t kAttrStride = 20;
constexpr std::uint32_t kGeomStride = 28;

// The one attribute-stream slot that is not aliased onto TEXCOORD0. See the census above.
constexpr std::uint8_t kLightmapUvSet = 4;

// ★ INDEX STRIDE IS 2 ON 3,879/3,879 STOCK INDEX BUFFERS. Not "usually" -- every one. So a mesh
//   with more than 65,536 vertices cannot be expressed as one buffer, and this path REFUSES rather
//   than silently truncating an index to 16 bits, which draws a plausible wrong triangle.
constexpr std::uint32_t kIndexStride = 2;
constexpr std::uint32_t kMaxVertices = 65536;

// ★ prim_type 4 (TRIANGLE LIST) on 7,545/7,545 stock draws.
constexpr std::uint32_t kPrimTriangleList = 4;

// ★ THE ALWAYS-VISIBLE LOD BAND, measured: first_row 0, span 1, near (0,0), far (1e5, 1e5) on
//   876/1,207 single-tier stock files (72.6%) and the modal band overall. An authored mesh has one
//   tier because it has one row; inventing distance bands for LODs that do not exist would cull
//   the only geometry there is.
constexpr float kFarPlane = 100000.0f;

// ★★ THE DESCRIPTOR WORDS, RE-CENSUSED SPLIT BY WHETHER THE TABLE IS POPULATED. The previous
//    reading here quoted "1,892/1,892 on every slot" and then wrote `count == 0 ? 0 : ...`, which
//    is a shape no stock file has: the seven slots that are EMPTY on every stock mesh (3, 4, 6, 7,
//    8, 9, 13) carry alignment 0 / word28 1 / word32 0x20 on 13,244 of 13,244 empty descriptors
//    (1,892 x 7, 100.0%). An empty table's descriptor words are the SAME as a populated one's.
//    The only slot that differs is 11 (meshshadersets), word32 0x1, on 1,892/1,892.
//    `capacity == count` on 13,244/15,136 POPULATED descriptors (87.5%); the 1,892 that differ are
//    one slot per file.
constexpr std::uint32_t kDescWord28Value = 1;
constexpr std::uint64_t kDescWord32Value = 0x20;
constexpr std::uint64_t kDescWord32MeshShaderSets = 0x1;

std::int16_t to_snorm16(float v) noexcept {
    const float c = v < -1.0f ? -1.0f : (v > 1.0f ? 1.0f : v);
    const float scaled = c * 32767.0f;
    return static_cast<std::int16_t>(scaled < 0.0f ? scaled - 0.5f : scaled + 0.5f);
}

void put_snorm16(std::vector<std::uint8_t>& b, std::size_t off, float v) noexcept {
    const std::int16_t raw = to_snorm16(v);
    std::memcpy(b.data() + off, &raw, sizeof raw);
}

void put_f32(std::vector<std::uint8_t>& b, std::size_t off, float v) noexcept {
    std::memcpy(b.data() + off, &v, sizeof v);
}

// CGVertexFormat::Pack eType 3 -- UNORM16, value * 65535. The caller has already refused anything
// outside [0,1], so this rounds rather than clamps.
void put_unorm16(std::vector<std::uint8_t>& b, std::size_t off, float v) noexcept {
    const auto raw = static_cast<std::uint16_t>(v * 65535.0f + 0.5f);
    std::memcpy(b.data() + off, &raw, sizeof raw);
}

MeshVertexElement element(std::uint8_t usage, std::uint8_t usage_index, std::uint8_t type,
                          std::uint8_t components, std::uint8_t offset,
                          std::uint8_t stream) noexcept {
    MeshVertexElement e;
    e.usage = usage;
    e.usage_index = usage_index;
    e.type = type;
    e.components = components;
    e.offset = offset;
    e.stream = stream;
    e.step = 0;
    // CGVertexFormat::BytesUsed; the shared decoder REFUSES a
    // record whose `bytes` disagrees with it, so it is computed rather than written down.
    e.bytes = type < 2 ? components
                       : (type <= 6 ? static_cast<std::uint8_t>(2u * components)
                                    : (type == 7 ? 4u
                                                 : (type == 8 ? static_cast<std::uint8_t>(4u * components)
                                                              : 4u)));
    return e;
}

}  // namespace

Result<MeshImage> one_row_image(const model::MeshBody& body,
                                       std::span<const std::uint64_t> material_names,
                                       std::span<const std::uint32_t> submesh_material_index,
                                       const DynamicInstancing* dynamic) {
    const std::size_t vertices = body.positions.size();
    if (vertices == 0 || body.indices.empty()) {
        return refuse<MeshImage>("MESH.BODY.EMPTY",
                                 "a mesh resource needs at least one triangle; this body has "
                                     + std::to_string(vertices) + " vertices and "
                                     + std::to_string(body.indices.size()) + " indices");
    }
    if (vertices > kMaxVertices) {
        return refuse<MeshImage>(
            "MESH.BODY.TOO_MANY_VERTICES",
            "this body has " + std::to_string(vertices)
                + " vertices and every stock index buffer is 16-bit (3,879/3,879), so it must be "
                  "split before it can be authored");
    }
    if (body.indices.size() % 3 != 0) {
        return refuse<MeshImage>("MESH.BODY.INDEX_COUNT",
                                 std::to_string(body.indices.size())
                                     + " indices is not a whole number of triangles");
    }
    for (std::uint32_t index : body.indices) {
        if (index >= vertices) {
            return refuse<MeshImage>("MESH.BODY.INDEX_RANGE",
                                     "index " + std::to_string(index) + " addresses vertex "
                                         + std::to_string(index) + " of "
                                         + std::to_string(vertices));
        }
    }
    // ★ A PARALLEL ARRAY IS PARALLEL OR ABSENT. The format has one slot per vertex, so a
    //   half-populated attribute cannot be expressed; back-filling it with zeros is a black mesh or
    //   an untextured one that nobody can attribute later.
    const std::pair<const char*, std::size_t> parallel[] = {
        {"normals", body.normals.size()},
        {"tangents", body.tangents.size()},
        {"uv0", body.uv0.size()},
        {"uv1_lightmap", body.uv1_lightmap.size()},
        {"colors_rgba8", body.colors_rgba8.size()},
    };
    for (const auto& a : parallel) {
        if (a.second != 0 && a.second != vertices) {
            return refuse<MeshImage>("MESH.BODY.RAGGED",
                                     std::string(a.first) + " has " + std::to_string(a.second)
                                         + " entries against " + std::to_string(vertices)
                                         + " positions");
        }
    }
    if (body.submeshes.empty()) {
        return refuse<MeshImage>("MESH.BODY.NO_SUBMESH", "a mesh body declares no submesh");
    }
    // The draws of a mesh row partition its index buffer exactly on 3,879/3,879 stock meshes; a
    // gap or an overlap here is a draw that renders someone else's triangles.
    std::size_t covered = 0;
    for (const model::MeshSubmesh& sm : body.submeshes) {
        if (static_cast<std::size_t>(sm.first_index) != covered) {
            return refuse<MeshImage>("MESH.BODY.SUBMESH_GAP",
                                     "submesh starts at index " + std::to_string(sm.first_index)
                                         + " where the previous one ended at "
                                         + std::to_string(covered));
        }
        covered += sm.index_count;
    }
    if (covered != body.indices.size()) {
        return refuse<MeshImage>("MESH.BODY.SUBMESH_SPAN",
                                 "the submeshes cover " + std::to_string(covered) + " of "
                                     + std::to_string(body.indices.size()) + " indices");
    }

    MeshImage img;
    MeshResource& res = img.resource;

    // ★★ THE ELEMENT TABLE IS EMITTED IN THE STOCK APPEND ORDER, not a tidied one. The order is
    //    part of the record: `mesh_encoder_tests` asserts this exact eleven-element table occurs in
    //    the corpus, and it compares the lists element-for-element.
    MeshVertexBuffer vb;
    vb.elements.push_back(element(kUsagePosition, 0, kTypeFloat32, 3, 0, 1));
    vb.elements.push_back(element(kUsagePrevPosition, 0, kTypeFloat32, 3, 0, 1));
    vb.elements.push_back(element(kUsageColor, 1, kTypeUnorm8, 4, 0, 0));
    vb.elements.push_back(element(kUsageColor, 0, kTypeUnorm8, 4, 4, 0));
    vb.elements.push_back(element(kUsageTexCoord, 0, kTypeFloat32, 2, 8, 0));
    vb.elements.push_back(element(kUsageTexCoord, 1, kTypeFloat32, 2, 8, 0));
    vb.elements.push_back(element(kUsageTexCoord, 2, kTypeFloat32, 2, 8, 0));
    vb.elements.push_back(element(kUsageTexCoord, 3, kTypeFloat32, 2, 8, 0));
    vb.elements.push_back(element(kUsageTexCoord, kLightmapUvSet, kTypeUnorm16, 2, 16, 0));
    vb.elements.push_back(element(kUsageNormal, 0, kTypeSnorm16, 4, 12, 1));
    vb.elements.push_back(element(kUsageTangent, 0, kTypeSnorm16, 4, 20, 1));
    vb.gpu_offset = 0;
    vb.stream_offset[0] = 0;
    vb.stream_offset[1] = kAttrStride * static_cast<std::uint32_t>(vertices);
    vb.stream_vertices[0] = static_cast<std::uint32_t>(vertices);
    vb.stream_vertices[1] = static_cast<std::uint32_t>(vertices);
    vb.vertex_count = static_cast<std::uint32_t>(vertices);
    res.vertex_buffers.push_back(vb);

    const std::size_t attr_bytes = static_cast<std::size_t>(kAttrStride) * vertices;
    const std::size_t geom_bytes = static_cast<std::size_t>(kGeomStride) * vertices;
    std::vector<std::uint8_t> stream(attr_bytes + geom_bytes, 0);
    // ★★ THE SECOND UV SET IS UNORM16 AND UNORM16 CANNOT HOLD A TILING UV. Its slot is 4 bytes of
    //    normalised [0,1] pair, so a coordinate outside that range would be CLAMPED -- a silently
    //    wrong lightmap on a mesh whose counts, names and hashes all still check out. Refused
    //    instead, before a byte is written.
    for (std::size_t i = 0; i < body.uv1_lightmap.size(); ++i) {
        const float u = body.uv1_lightmap[i].x;
        const float v = body.uv1_lightmap[i].y;
        if (u < 0.0f || u > 1.0f || v < 0.0f || v > 1.0f) {
            return refuse<MeshImage>(
                "MESH.BODY.UV1_RANGE",
                "the second UV set is carried in TEXCOORD4, which is UNORM16x2 on 3,879/3,879 "
                "stock vertex buffers and can only express [0,1]; vertex "
                    + std::to_string(i) + " carries (" + std::to_string(u) + ", "
                    + std::to_string(v) + "). Clamping it would move the lightmap silently");
        }
    }
    for (std::size_t i = 0; i < vertices; ++i) {
        const std::size_t a = i * kAttrStride;
        // ★ NO VERTEX COLOUR MEANS OPAQUE WHITE, NOT ZERO. A zero here is alpha 0 and a black
        //   modulate: the mesh disappears or turns black, which reads as a lighting bug forever.
        //   Both sets get it: COLOR0 is all-white on 3,337/3,879 stock rows and COLOR1 on 795, and
        //   NEITHER set is all-zero on any of the 3,879 -- so zero is a shape stock never emits.
        const std::uint32_t rgba = i < body.colors_rgba8.size() ? body.colors_rgba8[i] : 0xFFFFFFFFu;
        std::memcpy(stream.data() + a + 0, &rgba, 4);   // COLOR.1
        std::memcpy(stream.data() + a + 4, &rgba, 4);   // COLOR.0
        // TEXCOORD0..3 declare these same eight bytes, exactly as stock does.
        if (i < body.uv0.size()) {
            put_f32(stream, a + 8, body.uv0[i].x);
            put_f32(stream, a + 12, body.uv0[i].y);
        }
        if (i < body.uv1_lightmap.size()) {
            put_unorm16(stream, a + 16, body.uv1_lightmap[i].x);
            put_unorm16(stream, a + 18, body.uv1_lightmap[i].y);
        }

        const std::size_t g = attr_bytes + i * kGeomStride;
        // POSITION and PREVPOSITION declare these same twelve bytes. A static world mesh has not
        // moved, and stock encodes that by ALIASING rather than by storing the vector twice.
        put_f32(stream, g + 0, body.positions[i].x);
        put_f32(stream, g + 4, body.positions[i].y);
        put_f32(stream, g + 8, body.positions[i].z);
        if (i < body.normals.size()) {
            put_snorm16(stream, g + 12, body.normals[i].x);
            put_snorm16(stream, g + 14, body.normals[i].y);
            put_snorm16(stream, g + 16, body.normals[i].z);
            put_snorm16(stream, g + 18, 0.0f);
        }
        if (i < body.tangents.size()) {
            put_snorm16(stream, g + 20, body.tangents[i].x);
            put_snorm16(stream, g + 22, body.tangents[i].y);
            put_snorm16(stream, g + 24, body.tangents[i].z);
            // ★ THE BITANGENT SIGN IS CARRIED AS THE ARTIST AUTHORED IT. Stock tangent w is
            //   THREE-valued over 286,052 vertices: -32767 (83.9%), +32767 (15.2%), and 4,896 at
            //   +/-16383 (i.e. +/-0.5). Forcing +1 here would flip the handedness of every mirrored
            //   UV island's tangent frame -- a normal map lit from the wrong side, invisible in
            //   every count and visible only in the picture.
            put_snorm16(stream, g + 26, body.tangents[i].w);
        }
    }
    img.vertex_streams.push_back(std::move(stream));

    MeshIndexBuffer ib;
    ib.gpu_offset = static_cast<std::uint32_t>(attr_bytes + geom_bytes);
    ib.index_count = static_cast<std::uint32_t>(body.indices.size());
    ib.index_stride = kIndexStride;
    ib.reserved = 0;
    res.index_buffers.push_back(ib);
    std::vector<std::uint8_t> index_bytes(body.indices.size() * kIndexStride, 0);
    for (std::size_t i = 0; i < body.indices.size(); ++i) {
        const std::uint16_t narrow = static_cast<std::uint16_t>(body.indices[i]);
        std::memcpy(index_bytes.data() + i * kIndexStride, &narrow, 2);
    }
    img.index_streams.push_back(std::move(index_bytes));

    if (!submesh_material_index.empty()
        && submesh_material_index.size() != body.submeshes.size()) {
        return refuse<MeshImage>("MESH.BODY.MATERIAL_INDEX",
                                 "the caller supplied " + std::to_string(submesh_material_index.size())
                                     + " material indices for " + std::to_string(body.submeshes.size())
                                     + " submeshes");
    }
    for (std::size_t sidx = 0; sidx < body.submeshes.size(); ++sidx) {
        const model::MeshSubmesh& sm = body.submeshes[sidx];
        MeshDraw d;
        d.material_index = submesh_material_index.empty() ? 0u : submesh_material_index[sidx];
        if (!material_names.empty() && d.material_index >= material_names.size()) {
            return refuse<MeshImage>("MESH.BODY.MATERIAL_INDEX",
                                     "submesh " + std::to_string(sidx) + " names material row "
                                         + std::to_string(d.material_index) + " of "
                                         + std::to_string(material_names.size()));
        }
        // One shaderset row is emitted per draw, so the draw's row is its own index. The per-mesh
        // init indexes the shaderset instances by this word unchecked (< rows on 7,545/7,545 draws).
        d.shaderset_index = static_cast<std::uint32_t>(sidx);
        for (std::uint32_t& extra : d.shaderset_extra) extra = 0xFFFFFFFFu;
        d.prim_type = kPrimTriangleList;
        d.first_vertex = 0;
        d.vertex_count = static_cast<std::uint32_t>(vertices);
        d.first_index = sm.first_index;
        d.index_count = sm.index_count;
        res.draws.push_back(d);
    }

    MeshRow row;
    row.vertex_buffer = 0;
    row.index_buffer = 0;
    row.draw_first = 0;
    row.draw_count = static_cast<std::uint32_t>(res.draws.size());
    for (std::size_t k = 0; k < 3; ++k) {
        row.aabb_min[k] = body.positions[0].x;
        row.aabb_max[k] = body.positions[0].x;
    }
    float lo[3] = {body.positions[0].x, body.positions[0].y, body.positions[0].z};
    float hi[3] = {lo[0], lo[1], lo[2]};
    for (const Vec3& p : body.positions) {
        const float v[3] = {p.x, p.y, p.z};
        for (std::size_t k = 0; k < 3; ++k) {
            lo[k] = v[k] < lo[k] ? v[k] : lo[k];
            hi[k] = v[k] > hi[k] ? v[k] : hi[k];
        }
    }
    for (std::size_t k = 0; k < 3; ++k) {
        row.aabb_min[k] = lo[k];
        row.aabb_max[k] = hi[k];
        row.sphere[k] = 0.5f * (lo[k] + hi[k]);
    }
    float radius = 0.0f;
    for (const Vec3& p : body.positions) {
        const float dx = p.x - row.sphere[0];
        const float dy = p.y - row.sphere[1];
        const float dz = p.z - row.sphere[2];
        const float d2 = dx * dx + dy * dy + dz * dz;
        if (d2 > radius) radius = d2;
    }
    row.sphere[3] = std::sqrt(radius);
    row.flags = dynamic != nullptr ? kDynamicMeshFlags : kImportedMeshFlags;
    res.meshes.push_back(row);
    img.gpu_size = static_cast<std::uint64_t>(attr_bytes + geom_bytes) + body.indices.size() * kIndexStride;
    return Result<MeshImage>(std::move(img));
}

// Stock packs a row's vertex buffer straight after the previous row's indices, rounded up to 4 bytes: of the row
// joins measured, the gap is 0 bytes on 1,798 (the end already 4-aligned) and 2 bytes on 104 (a 2-aligned end).
void append_row(MeshImage& img, MeshImage&& part) {
    MeshResource& res = img.resource;
    const std::size_t gpu_base = align_up(static_cast<std::size_t>(img.gpu_size), 4);
    const auto draw_base = static_cast<std::uint32_t>(res.draws.size());
    MeshVertexBuffer vb = part.resource.vertex_buffers[0];
    vb.gpu_offset += static_cast<std::uint32_t>(gpu_base);
    MeshIndexBuffer ib = part.resource.index_buffers[0];
    ib.gpu_offset += static_cast<std::uint32_t>(gpu_base);
    MeshRow row = part.resource.meshes[0];
    row.vertex_buffer = static_cast<std::uint32_t>(res.vertex_buffers.size());
    row.index_buffer = static_cast<std::uint32_t>(res.index_buffers.size());
    row.draw_first = draw_base;
    for (MeshDraw d : part.resource.draws) {
        d.shaderset_index += draw_base;
        res.draws.push_back(d);
    }
    res.vertex_buffers.push_back(vb);
    res.index_buffers.push_back(ib);
    res.meshes.push_back(row);
    img.vertex_streams.push_back(std::move(part.vertex_streams[0]));
    img.index_streams.push_back(std::move(part.index_streams[0]));
    img.gpu_size = gpu_base + part.gpu_size;
}

namespace {
std::string metres(float m) { return std::format("{:.2f} m", m); }
}  // namespace

namespace {
bool g_lod_level_one_row = false;
}  // namespace

void detail::set_lod_level_one_row_mutant(bool on) noexcept { g_lod_level_one_row = on; }

std::uint64_t lod_near_hash(const model::MeshBody& near, std::span<const model::MeshBody* const> near_rows) {
    std::uint64_t hash = 1469598103934665603ull;
    const auto mix = [&hash](std::uint32_t word) {
        for (int shift = 0; shift < 32; shift += 8) {
            hash ^= (word >> shift) & 0xFFu;
            hash *= 1099511628211ull;
        }
    };
    const auto mix_body = [&mix](const model::MeshBody& body) {
        mix(static_cast<std::uint32_t>(body.positions.size()));
        for (const auto& p : body.positions) {
            mix(std::bit_cast<std::uint32_t>(p.x));
            mix(std::bit_cast<std::uint32_t>(p.y));
            mix(std::bit_cast<std::uint32_t>(p.z));
        }
        for (const std::uint32_t index : body.indices) mix(index);
        for (const model::MeshSubmesh& sm : body.submeshes) {
            mix(sm.first_index);
            mix(sm.index_count);
        }
    };
    mix_body(near);
    for (const model::MeshBody* row : near_rows) mix_body(*row);
    return hash;
}

namespace {
bool g_band_material_by_place = false;
}  // namespace

void detail::set_band_material_by_place_mutant(bool on) noexcept { g_band_material_by_place = on; }

std::vector<std::uint32_t> lod_band_material_follows(std::span<const int> near_materials, std::span<const int> band_materials) {
    std::vector<std::uint32_t> follows;
    follows.reserve(band_materials.size());
    for (std::size_t k = 0; k < band_materials.size(); ++k) {
        if (g_band_material_by_place) {
            follows.push_back(k < near_materials.size() ? static_cast<std::uint32_t>(k) : model::kBandOwnMaterial);
            continue;
        }
        const auto same = std::ranges::find(near_materials, band_materials[k]);
        follows.push_back(same != near_materials.end() ? static_cast<std::uint32_t>(same - near_materials.begin())
                                                       : model::kBandOwnMaterial);
    }
    return follows;
}

std::size_t split_near_level_parts(const model::MeshBody& near, const std::function<const model::MeshBody*(ResourceId)>& mesh_of) {
    std::vector<const model::MeshBody*> rows;
    for (const model::MeshLodBand& band : near.lod_tiers) {
        if (band.from_m != 0.0f) break;
        rows.push_back(mesh_of(band.mesh));
        if (rows.back() == nullptr) return 0;
    }
    if (rows.empty()) return 0;
    const std::uint64_t stamp = lod_near_hash(near, rows);
    const bool intact = std::ranges::all_of(near.lod_tiers, [stamp](const model::MeshLodBand& band) { return band.near_hash == stamp; });
    return intact ? rows.size() + 1 : 0;
}

std::vector<std::uint32_t> draw_row_sources(const model::MeshBody& near, const std::function<const model::MeshBody*(ResourceId)>& mesh_of) {
    std::vector<std::uint32_t> near_only(near.submeshes.size());
    for (std::uint32_t i = 0; i < near_only.size(); ++i) near_only[i] = i;
    std::vector<std::uint32_t>          source = near_only;
    std::vector<const model::MeshBody*> near_rows;
    for (const model::MeshLodBand& band : near.lod_tiers) {
        const model::MeshBody* level = mesh_of(band.mesh);
        if (level == nullptr) return near_only;
        if (band.from_m == 0.0f) near_rows.push_back(level);
        for (std::size_t k = 0; k < level->submeshes.size(); ++k) {
            std::uint32_t like = k < band.near_submesh.size() ? band.near_submesh[k] : model::kBandOwnMaterial;
            if (like >= near.submeshes.size()) {
                const auto same = std::ranges::find(near.submeshes, level->submeshes[k].material, &model::MeshSubmesh::material);
                like = same != near.submeshes.end() ? static_cast<std::uint32_t>(same - near.submeshes.begin()) : 0;
            }
            source.push_back(like);
        }
    }
    if (near.lod_tiers.empty()) return near_only;
    const std::uint64_t stamp = lod_near_hash(near, near_rows);
    const bool edited = std::ranges::any_of(near.lod_tiers, [stamp](const model::MeshLodBand& band) { return band.near_hash != stamp; });
    return edited ? near_only : source;
}

namespace {
bool g_near_level_collision_one_row = false;
}  // namespace

void detail::set_near_level_collision_one_row_mutant(bool on) noexcept { g_near_level_collision_one_row = on; }

std::optional<JoinedMesh> near_level_joined(const model::MeshBody& near,
                                            const std::function<const model::MeshBody*(ResourceId)>& mesh_of) {
    if (g_near_level_collision_one_row || near.lod_tiers.empty() || near.lod_tiers.front().from_m != 0.0f) return std::nullopt;
    JoinedMesh joined{near.positions, near.indices};
    for (const model::MeshLodBand& band : near.lod_tiers) {
        if (band.from_m != 0.0f) break;
        const model::MeshBody* row = mesh_of(band.mesh);
        if (row == nullptr) continue;
        const auto base = static_cast<std::uint32_t>(joined.positions.size());
        joined.positions.insert(joined.positions.end(), row->positions.begin(), row->positions.end());
        joined.indices.reserve(joined.indices.size() + row->indices.size());
        for (const std::uint32_t index : row->indices) joined.indices.push_back(base + index);
    }
    return joined;
}

Result<MeshImage> mesh_image_from_body(const model::MeshBody& body,
                                       std::span<const std::uint64_t> material_names,
                                       std::span<const std::uint32_t> submesh_material_index,
                                       const DynamicInstancing* dynamic,
                                       std::span<const LodBandBody> lod_bands,
                                       std::span<const DynamicInstancing> material_rows) {
    std::span<const model::MeshLodBand> tiers = body.lod_tiers;
    std::size_t found = 0;
    for (const LodBandBody& band : lod_bands) found += band.body != nullptr ? 1 : 0;
    if (lod_bands.size() != tiers.size() || found != tiers.size()) {
        return refuse<MeshImage>("MESH.BODY.LOD_BANDS", "the mesh names " + std::to_string(tiers.size())
                                                            + " levels of detail past its own and the export found "
                                                            + std::to_string(found));
    }
    std::size_t near_rows = 0;
    while (near_rows < tiers.size() && tiers[near_rows].from_m == 0.0f) ++near_rows;
    // An edited near mesh draws its own level alone: the farther levels still hold the unedited model, which would show
    // past their distance. A near level split into rows cannot: the edit reached its first row only.
    if (!tiers.empty()) {
        std::vector<const model::MeshBody*> rows;
        for (std::size_t i = 0; i < near_rows; ++i) rows.push_back(lod_bands[i].body);
        const std::uint64_t near = lod_near_hash(body, rows);
        const bool edited = std::ranges::any_of(tiers, [near](const model::MeshLodBand& band) { return band.near_hash != near; });
        if (edited && near_rows > 0) {
            return refuse<MeshImage>("MESH.BODY.LOD_PARTS_EDITED", "it is one object in " + std::to_string(near_rows + 1)
                                                                  + " parts, because it has more than 65,535 points, and an edit "
                                                                    "changed its first part only, so the other parts would draw "
                                                                    "unedited. Undo the edit, or re-import the model: with Keep "
                                                                    "levels of detail it is rebuilt from the file, and without it "
                                                                    "each part is its own object and takes edits");
        }
        if (edited) {
            tiers = {};
            lod_bands = {};
        }
    }
    struct Level {
        std::size_t rows{};
        float       from_m{};
        float       to_m{};
    };
    std::vector<Level> levels;   // past the near level
    for (std::size_t i = near_rows; i < tiers.size(); ++i) {
        if (!levels.empty() && tiers[i].from_m == levels.back().from_m && tiers[i].to_m == levels.back().to_m) {
            ++levels.back().rows;
        } else {
            levels.push_back({1, tiers[i].from_m, tiers[i].to_m});
        }
    }
    if (levels.size() + 1 > kMostLodTiers) {
        return refuse<MeshImage>("MESH.BODY.LOD_COUNT", "the mesh has " + std::to_string(levels.size() + 1)
                                                            + " levels of detail; the game's models have at most "
                                                            + std::to_string(kMostLodTiers));
    }
    for (std::size_t k = 0; k < levels.size(); ++k) {
        const Level& level = levels[k];
        const float starts_after = k == 0 ? 0.0f : levels[k - 1].to_m;
        const bool joined = k == 0 ? level.from_m > 0.0f : level.from_m == starts_after;
        if (!joined || !(level.to_m > level.from_m)) {
            return refuse<MeshImage>("MESH.BODY.LOD_RANGE",
                                     "level of detail " + std::to_string(k + 1) + " draws from " + metres(level.from_m)
                                         + " to " + metres(level.to_m) + "; each level must start where the one before it ends ("
                                         + metres(starts_after) + ") and end further out");
        }
    }
    for (std::size_t i = 0; i < near_rows && !levels.empty(); ++i) {
        if (tiers[i].to_m == levels.front().from_m) continue;
        return refuse<MeshImage>("MESH.BODY.LOD_RANGE", "a part of the near level ends at " + metres(tiers[i].to_m)
                                                            + "; the near level ends where level of detail 1 starts ("
                                                            + metres(levels.front().from_m) + ")");
    }
    Result<MeshImage> first = one_row_image(body, material_names, submesh_material_index, dynamic);
    if (!first.has_value()) return first;
    MeshImage img = std::move(first.value());
    for (std::size_t i = 0; i < lod_bands.size(); ++i) {
        const LodBandBody& band = lod_bands[i];
        std::vector<std::uint32_t> materials(band.submesh_material_index.begin(), band.submesh_material_index.end());
        const std::vector<std::uint32_t>& follows = tiers[i].near_submesh;
        for (std::size_t k = 0; k < materials.size() && k < follows.size(); ++k) {
            if (follows[k] < submesh_material_index.size()) materials[k] = submesh_material_index[follows[k]];
        }
        Result<MeshImage> part = one_row_image(*band.body, material_names, materials, dynamic);
        if (!part.has_value()) return part;
        append_row(img, std::move(part.value()));
    }
    MeshResource& res = img.resource;

    // One lodtiers row per level over its mesh rows, in ascending row order, each band starting where the last ends
    // (near0 == far0 of the tier before on 678 of the 685 multi-tier stock files). near1 == near0, and far1 runs
    // kLodFadeWidth past far0 so the next level fades in over it, the shape of 305 of the 420 imported-class multi-tier
    // files. The last level, and the always-drawn single level, end at far1 == far0, as stock's do.
    std::uint32_t next_row = 0;
    for (std::size_t k = 0; k <= levels.size(); ++k) {
        const auto rows = static_cast<std::uint32_t>(k == 0 ? 1 + near_rows : levels[k - 1].rows);
        MeshLodTier tier;
        tier.first_row = next_row;
        tier.row_span = g_lod_level_one_row ? 1u : rows;
        next_row += rows;
        tier.near0 = k == 0 ? 0.0f : levels[k - 1].from_m;
        tier.near1 = tier.near0;
        tier.far0 = k < levels.size() ? levels[k].from_m : (k == 0 ? kFarPlane : levels[k - 1].to_m);
        tier.far1 = k < levels.size() ? tier.far0 * (1.0f + kLodFadeWidth) : tier.far0;
        res.lod_tiers.push_back(tier);
    }

    res.material_names.assign(material_names.begin(), material_names.end());


    // ★★ ONE SHADERSET ROW PER DRAW. This is the MODAL shape, not a universal one, and the earlier
    //    reading here ("1,892/1,892 stock files carry it") was false: rows == draws on 1,243/1,892
    //    (65.7%), rows < draws on 630 and rows > draws on 19. One row per draw is what a
    //    single-tier authored mesh wants and it is the plurality of the corpus, so it is emitted --
    //    but as a choice with a denominator, not as a law.
    //    A static model's row writes words 8 and 20; the rest stay zero. CGInstancedModel::Load
    //    replaces a row's symbol (+0) and index (+16) from the level's override but always takes
    //    the material from the model's own row.
    img.raw_tables.assign(kSlotCount, {});
    img.raw_tables[11].assign(res.draws.size() * kSlots[11].stride, 0);
    // Row word 20 is the material CGInstancedModel::Load initialises the row's shader inputs from
    // (materials[row.u32@20]), so each row names its draw's material.
    for (std::size_t d = 0; d < res.draws.size(); ++d) {
        std::uint8_t* shaderset_row = img.raw_tables[11].data() + d * kSlots[11].stride;
        // Every stock row also names its material by symbol (5,173/5,173 rows); check_kfclvl refuses one that does not.
        const std::uint64_t material = res.draws[d].material_index < material_names.size() ? material_names[res.draws[d].material_index] : 0;
        std::memcpy(shaderset_row + kShaderSetRowMaterial, &res.draws[d].material_index, 4);
        std::memcpy(shaderset_row + kShaderSetRowSymbol, &material, 8);
        if (dynamic == nullptr) continue;
        const std::uint32_t at = res.draws[d].material_index;
        const DynamicInstancing& row = at < material_rows.size() && material_rows[at].shaderset != 0 ? material_rows[at] : *dynamic;
        std::memcpy(shaderset_row, &row.shaderset, 8);
        std::memcpy(shaderset_row + kShaderSetRowElement, &row.element, 4);
    }

    // The u64table is one bit per mesh, all clear: the per-model init reads the word for every mesh,
    // and a single-mesh stock row has the bit clear on 982/988 models.
    const std::size_t mesh_bit_words = (res.meshes.size() + 63) / 64;
    img.raw_tables[kSlotMeshBits].assign(mesh_bit_words * kSlots[kSlotMeshBits].stride, 0);

    const std::size_t model_counts[kSlotCount] = {
        res.meshes.size(), res.draws.size(), res.vertex_buffers.size(), 0, 0,
        res.index_buffers.size(), 0, 0, 0, 0, res.material_names.size(), res.draws.size(),
        res.lod_tiers.size(), 0, mesh_bit_words};
    const std::uint32_t alignments[kSlotCount]{};
    img.tables.resize(kSlotCount);
    for (std::size_t i = 0; i < kSlotCount; ++i) {
        MeshTableMeta& m = img.tables[i];
        m.count = model_counts[i];
        m.capacity = i == kSlotMeshBits ? std::max<std::uint64_t>(m.count, kMeshBitsCapacity) : m.count;
        m.size = m.capacity * kSlots[i].stride;
        m.alignment = alignments[i];
        // ★ AN EMPTY TABLE'S DESCRIPTOR WORDS ARE NOT ZERO. 13,244 of 13,244 empty stock
        //   descriptors carry word28 1 / word32 0x20 -- the same words a populated one carries.
        //   Emitting 0/0 here produced a descriptor block no stock file has, on every slot the
        //   authored mesh leaves empty.
        m.word28 = kDescWord28Value;
        m.word32 = (i == 11) ? kDescWord32MeshShaderSets : kDescWord32Value;
    }
    std::vector<std::size_t> offsets;
    std::size_t header_size = 0;
    std::string error;
    if (!walk_counts(model_counts, alignments, 0, offsets, header_size, error)) return refuse<MeshImage>("MESH.BODY.WALK", error);

    // Header words 856-887 are outside the modelled layout, so they travel as residue. +856 is the
    // mesh-row count on 1,892/1,892 stock models; +864 is the CGLightMapResource symbol, and -1 is
    // Load's "none" (1,883/1,892; the rest name a real lightmap, none is 0). An imported mesh is
    // lightmapped per instance through the static-instance table, as stock level geometry is, so it
    // carries -1. +872 is a 32-bit value no engine reader was found for and stays 0.
    carry(img, kMeshRowCountOffset, res.meshes.size(), 8);
    carry(img, kMeshRowCountOffset + 8, kNoLightMap, 8);

    // The unmodelled mesh-row and draw words carry what stock does: the value every stock row holds
    // where there is only one, and the imported flag class's own where the corpus has several.
    // Mesh +0..+23 are content hashes (408/408 repeated values sit on rows with identical bounds and
    // index count; none is zero). Stock's hash function is unknown, so the import hashes its streams.
    for (std::size_t r = 0; r < res.meshes.size(); ++r) {
        std::vector<std::uint8_t> content = img.vertex_streams[r];
        content.insert(content.end(), img.index_streams[r].begin(), img.index_streams[r].end());
        std::uint64_t hash = 0xCBF29CE484222325ull;
        const std::size_t mesh_row = offsets[kSlotMeshes] + r * kSlots[kSlotMeshes].stride;
        for (std::size_t w : kMeshHashWords) {
            hash = fnv1a64(content, hash);
            carry(img, mesh_row + w, hash, 8);
        }
    }
    for (const StockRowWordSet& set : kStockWordSets) {
        if (set.values.size() != 1 || row_word_modelled(set.slot, set.offset)) continue;
        const std::size_t rows = set.slot == kSlotMeshes ? res.meshes.size() : res.draws.size();
        for (std::size_t r = 0; r < rows; ++r) carry(img, offsets[set.slot] + r * kSlots[set.slot].stride + set.offset, set.values[0], 4);
    }
    for (std::size_t r = 0; r < res.meshes.size(); ++r) {
        const std::size_t mesh_row = offsets[kSlotMeshes] + r * kSlots[kSlotMeshes].stride;
        for (const auto& [offset, value] : kImportedMeshClassWords) carry(img, mesh_row + offset, value, 4);
    }
    for (std::size_t d = 0; d < res.draws.size(); ++d) {
        const std::size_t draw_row = offsets[kSlotDraws] + d * kSlots[kSlotDraws].stride;
        for (const auto& [offset, value] : dynamic != nullptr ? std::span(kDynamicDrawClassWords) : std::span(kImportedDrawClassWords)) {
            carry(img, draw_row + offset, value, 4);
        }
    }
    if (dynamic != nullptr) carry(img, kDynamicClassOffset, 1, 4);
    for (std::size_t v = 0; v < res.vertex_buffers.size(); ++v) {
        const std::size_t format = offsets[kSlotVertexBuffers] + v * kSlots[kSlotVertexBuffers].stride;
        for (std::size_t e = res.vertex_buffers[v].elements.size(); e < kVertexFormatSlots; ++e) carry(img, format + 8 * e, kVertexFormatFiller, 8);
    }
    std::sort(img.header_residue.begin(), img.header_residue.end());
    return Result<MeshImage>(std::move(img));
}

}  // namespace echo::codecs
