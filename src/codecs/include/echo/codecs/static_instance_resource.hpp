#pragma once

// CGStaticInstanceResourceWin10 -- the level's SGStaticInstancesData: which instanced-model asset
// each static prop draws, its shaderset rows and its lightmap-UV span. One file per level, named by
// the level.
//
// On disk: six descriptors (three 64-byte CMap headers, three 56-byte CTable headers), two u64
// words, then the six payloads back to back as flat `count x stride` rows. The CMaps have no bucket
// array on disk; the engine builds its hash at attach time. Layout from
// `SGStaticInstancesData::Inspect` [libr15 26294184] and the three `InspectTable<CMap<...>>`
// instantiations after it.
//
// No row holds a transform. An instance is keyed by its ACTOR's nodeid; where the prop stands comes
// from that actor's CTransformCR row. `model_slot` is a permutation of 0..n-1 on every stock level
// and the encoder refuses anything else, so a new instance takes slot n and needs a matching
// CStaticInstanceModelCR row (and CTransformCR row) appended for its actor. Growing the instance
// table is inserting sorted rows: count, capacity and byte size are all derived from the row
// count, because capacity == count on every
// stock level and the decoder refuses a file where it is not.

#include <cstdint>
#include <span>
#include <vector>

#include <echo_contracts.hpp>

namespace echo::codecs {

// SAssetData, keyed by the CGInstancedModelResource symbol.
struct StaticInstanceAsset {
    u64 model{};
    u32 first_shaderset{};   // first row of this model's run in `shadersets`
    u32 shaderset_row_count{};   // == the model's SGMeshShaderSet count (the engine hard-errors otherwise)
    u64 lightmap_page{};     // CGLightMap page its baked lighting reads, or kNoLightmapPage; the lit page differs per level
};
static_assert(sizeof(StaticInstanceAsset) == 24);

// SInstanceData, keyed by the owning actor's nodeid. `model_slot` is that actor's row in the
// level's CStaticInstanceModelCR table (placement_codec_tests, section C); the other words are
// carried, not interpreted.
struct StaticInstance {
    u64 actor{};
    u32 word8{};
    u16 asset_word{};
    u16 flag{};
    u32 model_slot{};
    u32 reserved{};
};
static_assert(sizeof(StaticInstance) == 24);

// SInstanceMeshData, keyed by the mesh bake id. The span addresses the level's per-vertex LIGHTUV
// sidecar in whole vertices (4 bytes each).
struct StaticInstanceMesh {
    u64 bake_id{};
    u32 first_lightmap_vertex{};
    u32 lightmap_vertex_count{};
};
static_assert(sizeof(StaticInstanceMesh) == 16);

struct KeyValue64 {
    u64 key{};
    u64 value{};
};
static_assert(sizeof(KeyValue64) == 16);

// The descriptor words that are not derived from the rows. `map_word` exists only on the three
// CMap headers.
struct StaticTableHeader {
    u32 alignment{};
    u32 flags{};
    u64 grow_chunk{};
    u64 map_word{};
};

struct StaticInstanceResource {
    std::vector<StaticInstanceAsset> assets;       // CMap<CSymbol64, SAssetData>        +0x000
    std::vector<StaticInstance>      instances;    // CMap<CSymbol64, SInstanceData>     +0x040
    std::vector<StaticInstanceMesh>  meshes;       // CMap<CSymbol64, SInstanceMeshData> +0x080
    std::vector<KeyValue64>          shadersets;   // CTable<CPair<CSymbol64, u64>>      +0x0C0
    std::vector<u64>                 actor_set;    // CSet<CSymbol64>                    +0x0F8
    std::vector<KeyValue64>          resource_map; // CMap-as-CTable                     +0x130
    StaticTableHeader                headers[6];
    u64                              word_168{};
    u64                              lightmap_uv_bytes{};   // +0x170
};

inline constexpr std::size_t kStaticInstanceHeaderBytes = 0x178;

// The engine's `meshes` key for mesh `m` (its index in the instanced model's mesh table) of the
// static instance owned by `actor`: rad_hash_seeded(actor, "mesh-<m>").
u64 lightmap_mesh_key(u64 actor, u32 mesh);

// The engine's lookup: a binary search of the signed-sorted `meshes` table. nullptr on a miss.
const StaticInstanceMesh* find_lightmap_mesh(const StaticInstanceResource&, u64 key);

// The actor's rows for meshes 0, 1, ... up to the first miss (stock tables have no gaps).
std::vector<StaticInstanceMesh> lightmap_meshes_of(const StaticInstanceResource&, u64 actor);

// Inserts a row keeping `meshes` signed-sorted; a row with the same key is replaced.
void put_lightmap_mesh(StaticInstanceResource&, const StaticInstanceMesh&);

inline constexpr u32 kNoLightmap = 0xFFFFFFFFu;   // word8 of an instance with no baked lighting
// SAssetData+16 of a model drawn without a lightmap page: 523 of the 2,299 asset rows of the 33
// stock tables. Every other stock value names its level's one textured CGLightMap page (1 to 13).
inline constexpr u64 kNoLightmapPage = 0xFFFFFFFFull;

Result<StaticInstanceResource>    decode_static_instance_resource(std::span<const u8>);
Result<std::vector<u8>>           encode_static_instance_resource(const StaticInstanceResource&);

}  // namespace echo::codecs
