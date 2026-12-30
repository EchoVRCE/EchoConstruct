#pragma once

// CGInstancedModelResourceWin10 -- the STATIC WORLD MESH resource: vertex buffers, index buffers,
// the vertex-format descriptor, the per-submesh draw ranges and the LOD tier bands.
//
// Derived byte-exactly in `recon/mesh_layouts/` (MESH_LAYOUTS.md).  Every constant in the .cpp
// carries the libr15 address of the engine function it was read out of; nothing here was fitted to
// the bytes.  Measured over the whole 1,892-file bucket and its 86.5 MB GPU sidecar:
//   closure 1892/1892 header + 1892/1892 GPU, round-trip 1892/1892 files and
//   4,734,160/4,734,160 + 86,481,624/86,481,624 bytes, and the decoded positions reproduce the
//   AABB the resource itself carries BIT-EXACTLY on 3,879/3,879 meshes.
//
// The resource is TWO files, both keyed by the same asset hash:
//   CGInstancedModelResourceWin10\<asset>.bin   the 888-byte header and its tables
//   0xE7A8AB5CEAEF49CB\<asset>.bin              the raw GPU bytes (= rad_hash(name + "gpu"))
// `decode` needs both.  Positions are in the MESH's own space, Y-up metres; the placement pose
// comes from the owning actor's CTransformCR, exactly as CStaticInstanceModelCR says.

#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace echo::codecs {

// CGVertexFormat::EUsage -- only POSITION is load-bearing for a decode; the rest are named so the
// renderer can find the stream it wants without re-deriving the format.
enum class MeshUsage : std::uint8_t {
    Position = 0,
    Color = 1,
    Normal = 2,
    Tangent = 3,
    TexCoord = 4,
    PrevPosition = 11,
};

// CGVertexFormat::EType, from CGVertexFormat::BytesUsed.
enum class MeshCompType : std::uint8_t {
    Unorm8 = 1,
    Unorm16 = 3,
    Snorm16 = 5,
    Float32 = 8,
};

// CGVertexFormat::SVertexElement -- eight packed bytes, in this order
// [CGVertexFormat::AppendElement].
struct MeshVertexElement {
    std::uint8_t usage = 0;
    std::uint8_t offset = 0;   // byte offset inside the vertex record of its stream
    std::uint8_t type = 0;
    std::uint8_t components = 0;
    std::uint8_t usage_index = 0;
    std::uint8_t bytes = 0;    // == BytesUsed(type, components)
    std::uint8_t stream = 0;
    std::uint8_t step = 0;     // instance step; 0 for every stock static mesh
};

// CGVertexBufferData, 336 B = CGVertexFormat(296) + 40.
struct MeshVertexBuffer {
    std::vector<MeshVertexElement> elements;
    std::uint32_t gpu_offset = 0;         // +296, byte offset into the GPU blob
    std::uint32_t stream_offset[4]{};     // +300 +304 +308 +312, byte offset of each stream
    std::uint32_t stream_vertices[4]{};   // +316 +320 +324 +328
    std::uint32_t vertex_count = 0;       // +332

    // max(offset + bytes) over the elements of `stream`.
    std::uint32_t vertex_size(std::uint32_t stream) const noexcept;
    const MeshVertexElement* find(MeshUsage usage, std::uint8_t index = 0) const noexcept;
};

// CGIndexBufferData, 16 B.
struct MeshIndexBuffer {
    std::uint32_t gpu_offset = 0;    // +0
    std::uint32_t index_count = 0;   // +4  (CGMesh::Initialize divides this by 3 for the tri count)
    std::uint32_t index_stride = 0;  // +8  bytes per index: 2 in every stock file
    std::uint32_t reserved = 0;      // +12 zero in every stock row
};

// CGRenderParams, 112 B -- ONE DRAW.  The (first_vertex, vertex_count) spans of a mesh's rows
// partition [0, vertex_count) and the (first_index, index_count) spans partition [0, index_count);
// both hold on 3,879/3,879 stock meshes.
struct MeshDraw {
    std::uint32_t material_index = 0;       // +40, into the resource's material-name table
    std::uint32_t shaderset_index = 0;      // +44
    std::uint32_t shaderset_extra[4]{};     // +48 +52 +56 +60, 0xFFFFFFFF = absent
    std::uint32_t prim_type = 0;            // +64, 4 = TRIANGLE LIST in every stock row
    std::uint32_t first_vertex = 0;         // +68
    std::uint32_t vertex_count = 0;         // +72
    std::uint32_t first_index = 0;          // +76
    std::uint32_t index_count = 0;          // +80
};

// CGMeshData, 152 B -- one mesh row.  A row is ONE (vertex buffer, index buffer) pair plus a
// contiguous run of draws.
struct MeshRow {
    std::uint32_t vertex_buffer = 0;   // +24
    std::uint32_t index_buffer = 0;    // +28
    std::uint32_t draw_first = 0;      // +52
    std::uint32_t draw_count = 0;      // +56
    float aabb_min[3]{};               // +60
    float aabb_max[3]{};               // +72
    float sphere[4]{};                 // +84 centre xyz, radius
    std::uint32_t flags = 0;           // +100
};

// SGInstancedModelLODData, 24 B.  The POPULATED tiers partition [0, meshes.size()) exactly on
// 1,892/1,892 stock files; an EMPTY tier carries first_row == 0xFFFF.  The first populated tier
// always has near0 == 0, so it is the near-field tier.
struct MeshLodTier {
    std::uint32_t first_row = 0;
    std::uint32_t row_span = 0;
    float near0 = 0.0f;
    float near1 = 0.0f;
    float far0 = 0.0f;
    float far1 = 0.0f;
};

struct MeshResource {
    std::vector<MeshRow> meshes;
    std::vector<MeshDraw> draws;
    std::vector<MeshVertexBuffer> vertex_buffers;
    std::vector<MeshIndexBuffer> index_buffers;
    std::vector<MeshLodTier> lod_tiers;
    std::vector<std::uint64_t> material_names;   // CSymbol64 each

    // The mesh rows that belong to the tier whose band contains `distance_metres`; when no band
    // matches, the first populated tier. Drawing every row instead of one tier's rows is the
    // 2.2-2.9x overdraw the previous editor shipped.
    std::vector<std::uint32_t> rows_for_distance(float distance_metres) const;
};

// The GPU blob stays with the resource because positions live in it, not in the header file.
class MeshResourceReader {
public:
    // `header` is the CGInstancedModelResourceWin10 file, `gpu` its 0xE7A8AB5CEAEF49CB sidecar.
    // Both spans must outlive the reader. Returns false and fills `error` on ANY inconsistency --
    // a decoder that keeps going past a bad descriptor produces confident garbage.
    bool decode(std::span<const std::uint8_t> header,
                std::span<const std::uint8_t> gpu,
                std::string& error);
    // The tables alone, checked against the GPU size the header states; no stream is read, so the
    // per-row accessors below return nothing. For readers of draws and material names only.
    bool decode_header(std::span<const std::uint8_t> header, std::string& error);

    const MeshResource& resource() const noexcept { return res_; }

    // Mesh-local positions of one mesh row, Y-up metres. Empty on failure.
    std::vector<float> positions(std::uint32_t mesh_row) const;
    // Unit normals of one mesh row (SNORM16x4 -> xyz float3), empty when the format has none.
    std::vector<float> normals(std::uint32_t mesh_row) const;
    // Tangents of one mesh row (SNORM16x4 -> xyzw float4, w the bitangent sign), empty when the format has none.
    std::vector<float> tangents(std::uint32_t mesh_row) const;
    // TEXCOORD set `set` as float2, empty when the format has none.
    std::vector<float> texcoords(std::uint32_t mesh_row, std::uint8_t set) const;
    // COLOR set `set` as RGBA8 (red in the low byte), empty when the format has none.
    std::vector<std::uint32_t> colours(std::uint32_t mesh_row, std::uint8_t set) const;
    // Triangle indices of one mesh row, widened to u32.
    std::vector<std::uint32_t> indices(std::uint32_t mesh_row) const;

private:
    bool decode(std::span<const std::uint8_t> header, std::span<const std::uint8_t> gpu, bool header_only, std::string& error);
    MeshResource res_;
    std::span<const std::uint8_t> gpu_{};
};

}  // namespace echo::codecs
