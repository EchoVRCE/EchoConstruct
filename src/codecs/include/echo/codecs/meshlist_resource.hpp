#pragma once

// CGMeshListResourceWin10 -- the PER-ACTOR / DYNAMIC mesh resource: the geometry every actor with
// a CModelCR draws, including the SKINNED character meshes.  Sibling of CGInstancedModelResource
// (the static world), and NOT the same container: this one is a stream of COUNT-PREFIXED tables,
// not a block of CTable descriptors.
//
// Derived in `recon/meshlist_layouts/` (MESHLIST_LAYOUTS.md).  Every constant in the .cpp carries
// the libr15 address of the engine function it was read out of; nothing here was fitted to bytes.
// Measured over the whole 626-file bucket and its 458.3 MB GPU sidecar:
//   closure     626/626 header and 626/626 GPU,
//   round-trip  626/626 files, 2,568,300/2,568,300 + 458,319,764/458,319,764 bytes,
//   and the decoded positions reproduce the AABB the resource itself carries BIT-EXACTLY on
//   3,762/3,762 meshes, and its bounding SPHERE to within 3.72e-5 on 3,762/3,762.
//
// The resource is TWO files, both keyed by the same asset hash:
//   CGMeshListResourceWin10\<asset>.bin   the count-prefixed tables
//   0xE642BFB1ABCF76DF\<asset>.bin        the raw GPU bytes (= rad_hash(name + "gpu"))
// `decode` needs both.  A 56-byte all-zero header with a 0-byte sidecar is VALID and means "no
// geometry": 61 of the 626 stock files are exactly that.
//
// Positions are in the MESH's own space, Y-up metres.  The placement pose comes from the owning
// actor's CTransformCR, joined to CModelCR by ACTORNODEID -- not by actorid, which is the unset
// sentinel 0xFFFF on every stock row of both types (MESHLIST_LAYOUTS.md section 9).

#include <array>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

#include <echo_contracts.hpp>

namespace echo::codecs {

// CGVertexFormat::EUsage.  0..4 and 11 are consumed from the sibling's derivation; 5 and 6 were
// read out of the engine's own usage-name table here ("BLENDINDICES", then
// "BLENDWEIGHT", contiguous between "TEXCOORD" and "SO_POSITION").  BlendIndices/BlendWeight do not occur in CGInstancedModelResource at all.
enum class MeshListUsage : std::uint8_t {
    Position = 0,
    Color = 1,
    Normal = 2,
    Tangent = 3,
    TexCoord = 4,
    BlendIndices = 5,
    BlendWeight = 6,
    PrevPosition = 11,
};

// CGVertexFormat::EType, from CGVertexFormat::BytesUsed.
enum class MeshListCompType : std::uint8_t {
    Uint8 = 0,
    Unorm8 = 1,
    Unorm16 = 3,
    Snorm16 = 5,
    Float32 = 8,
};

// CGVertexFormat::SVertexElement -- eight packed bytes, in this order
// [CGVertexFormat::AppendElement].
struct MeshListVertexElement {
    std::uint8_t usage = 0;
    std::uint8_t offset = 0;   // byte offset inside the vertex record of its stream
    std::uint8_t type = 0;
    std::uint8_t components = 0;
    std::uint8_t usage_index = 0;
    std::uint8_t bytes = 0;    // == BytesUsed(type, components)
    std::uint8_t stream = 0;
    std::uint8_t step = 0;
};

// CGVertexBufferData, 336 B = CGVertexFormat(296) + 40.
struct MeshListVertexBuffer {
    std::vector<MeshListVertexElement> elements;
    std::uint32_t gpu_offset = 0;         // +296
    std::uint32_t stream_offset[4]{};     // +300 +304 +308 +312, byte offset of each stream
    std::uint32_t stream_vertices[4]{};   // +316 +320 +324 +328
    std::uint32_t vertex_count = 0;       // +332

    // max(offset + bytes) over the elements of `stream`.
    // NOT the sum: the format ALIASES elements over one byte region.
    std::uint32_t vertex_size(std::uint32_t stream) const noexcept;
    const MeshListVertexElement* find(MeshListUsage usage, std::uint8_t index = 0) const noexcept;
    bool skinned() const noexcept;
};

// CGIndexBufferData, 16 B.  +4 is an INDEX COUNT, not a byte size: CGMesh::Initialize computes the
// triangle count as *(u32*)(ib + 4) / 3.
struct MeshListIndexBuffer {
    std::uint32_t gpu_offset = 0;
    std::uint32_t index_count = 0;
    std::uint32_t index_stride = 0;  // bytes per index: 2 on 3,759 stock rows, 4 on 3
    std::uint32_t reserved = 0;      // 0 on 3,762/3,762
};

// CGRenderParams, 112 B -- ONE DRAW.  material_index and shaderset_index address tables the CALLER
// supplies, not tables inside this resource: CGMesh::Initialize indexes a 144-byte material array
// off SGMeshInit+40 and a 312-byte shaderset-instance array off SGMeshInit+48.
// This resource carries NO material-name table -- see the
// renderer contract in MESHLIST_LAYOUTS.md section 8.
struct MeshListDraw {
    std::uint32_t material_index = 0;    // +40
    std::uint32_t shaderset_index = 0;   // +44
    std::uint32_t shaderset_extra[4]{};  // +48 +52 +56 +60, 0xFFFFFFFF = absent
    std::uint32_t prim_type = 0;         // +64, 4 = TRIANGLE LIST on 5,632/5,632 stock rows
    std::uint32_t first_vertex = 0;      // +68
    std::uint32_t vertex_count = 0;      // +72
    std::uint32_t first_index = 0;       // +76
    std::uint32_t index_count = 0;       // +80
    std::int32_t  sort_priority = 0;     // +88, the translucent sort key ahead of distance
};

// CGMeshData, 152 B -- one mesh row: ONE (vertex buffer, index buffer) pair plus a contiguous run
// of draws.  mesh <-> vertex buffer is 1:1 on all 565 populated stock files.
struct MeshListRow {
    std::uint32_t vertex_buffer = 0;   // +24
    std::uint32_t index_buffer = 0;    // +28
    std::uint32_t draw_first = 0;      // +52
    std::uint32_t draw_count = 0;      // +56
    float aabb_min[3]{};               // +60
    float aabb_max[3]{};               // +72
    float sphere[4]{};                 // +84 centre xyz, radius
    std::uint32_t flags = 0;           // +100
    std::uint32_t scene_set_mask = 0;  // +128
    // A scene mesh list's lighting: the page CGScene::PrivInitMeshes hands CGMesh::SetLightMap
    // (scene+2120 + 40 * page) and the slice set the draw's
    // reflectioncb.k_lightmap_index carries [INFERRED, DYSON_BACKDROP.md Round 2]. 0xFFFFFFFF = none.
    std::uint32_t lightmap_page = 0xFFFFFFFFu;   // +132
    std::uint32_t lightmap_set = 0xFFFFFFFFu;    // +136
};

struct MeshListResource {
    std::vector<MeshListRow> meshes;
    std::vector<MeshListDraw> draws;
    std::vector<MeshListVertexBuffer> vertex_buffers;
    std::vector<MeshListIndexBuffer> index_buffers;
    // Per-mesh index into the constant-buffer table declared by the trailer.  Populated on 29 of
    // 626 stock files; when populated its length equals meshes.size()
    // (GetMeshRuntimeData).
    std::vector<std::uint32_t> cbuffer_indices;
    std::uint32_t cbuffer_count = 0;      // trailer +560
    std::uint32_t cbuffer_gpu_offset = 0; // trailer +564
    std::uint64_t gpu_size = 0;           // trailer +568, == the sidecar's byte length
    std::size_t   meshes_offset = 0;      // the header byte the CGMeshData table starts at
    std::size_t   draws_offset = 0;       // the header byte the renderparams table starts at

    // THE DRAW LAW, measured on 3,762/3,762 stock meshes: the DISTINCT
    // (first_vertex, vertex_count, first_index, index_count) ranges of a mesh's draws partition its
    // vertex and index buffers exactly.  A range that appears more than once is an extra MATERIAL
    // PASS -- every repeat differs in material_index and shaderset_index and in nothing else about
    // its geometry.  Summing every row triples nothing but doubles the submitted triangles:
    // 13,456,122 across all rows against 6,963,019 of distinct geometry.
    // Returns the indices into `draws` of the FIRST occurrence of each distinct range.
    std::vector<std::uint32_t> distinct_draws(std::uint32_t mesh_row) const;
};

// BACKDROP: zeroes index_count (+80) in `header` for every draw over each piece's range, every material pass of it,
// so the engine submits nothing there while the buffers stay as they are. `decoded` is `header` decoded.
// Returns the pieces that name no draw.
std::vector<model::BackdropPiece> hide_meshlist_pieces(std::vector<std::uint8_t>& header, const MeshListResource& decoded,
                                                std::span<const model::BackdropPiece> pieces);

// BACKDEL1: hide_meshlist_pieces, and the piece's geometry goes too: its indices in `gpu` are zeroed, so even a draw
// over the range collapses to one point. Rows and buffers keep their places, which the PVS and culling tree index.
std::vector<model::BackdropPiece> delete_meshlist_pieces(std::vector<std::uint8_t>& header, std::vector<std::uint8_t>& gpu,
                                                  const MeshListResource& decoded, std::span<const model::BackdropPiece> pieces);

class MeshListReader {
public:
    // `header` is CGMeshListResourceWin10\<asset>.bin, `gpu` is 0xE642BFB1ABCF76DF\<asset>.bin.
    bool decode(const std::vector<std::uint8_t>& header,
                const std::vector<std::uint8_t>& gpu,
                std::string& error);

    const MeshListResource& resource() const noexcept { return res_; }

    // The header walk landed exactly on EOF.  CLOSURE IS NOT ROUND-TRIP.
    bool header_closed() const noexcept { return header_closed_; }
    // Every GPU extent lies inside the blob and none overlaps another.
    bool gpu_closed() const noexcept { return gpu_closed_; }

    // Mesh-local positions, xyz triples, Y-up metres.  Empty if the row has no POSITION.
    std::vector<float> positions(std::uint32_t mesh_row) const;
    // Unit normals, xyz triples, decoded from SNORM16x4.
    std::vector<float> normals(std::uint32_t mesh_row) const;
    // Texture coordinates for one usage index.
    std::vector<float> texcoords(std::uint32_t mesh_row, std::uint8_t index) const;
    std::vector<float> tangents(std::uint32_t mesh_row) const;
    // Raw UNORM8x4 words, empty when the set is absent or not four bytes.
    std::vector<std::uint32_t> colours(std::uint32_t mesh_row, std::uint8_t set) const;
    // Bone indices (4 per vertex) and weights (4 per vertex, normalised).  Empty when the row's
    // vertex format is not skinned -- 922 of 3,762 stock buffers are.
    std::vector<std::uint8_t> blend_indices(std::uint32_t mesh_row) const;
    std::vector<float> blend_weights(std::uint32_t mesh_row) const;
    // Triangle list.
    std::vector<std::uint32_t> indices(std::uint32_t mesh_row) const;

private:
    MeshListResource res_;
    std::vector<std::uint8_t> gpu_;
    bool header_closed_ = false;
    bool gpu_closed_ = false;

    std::vector<float> read_float_stream(std::uint32_t mesh_row, MeshListUsage usage,
                                         std::uint8_t index, std::uint32_t want) const;
};

// BACKDEL2: each piece's triangles, every distinct draw over its range, in the list's space: world space for a scene
// mesh list, which the renderer draws untransformed. Read them before delete_meshlist_pieces zeroes the indices.
std::vector<std::array<Vec3, 3>> meshlist_piece_triangles(const MeshListReader& reader,
                                                          std::span<const model::BackdropPiece> pieces);

}  // namespace echo::codecs
