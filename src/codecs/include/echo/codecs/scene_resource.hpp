#pragma once

// CGSceneResourceWin10 -- the level's CGSceneData: lights, GI volumes, sound topology, the scene
// node graph, scene sets and the culling box tree. One file per level (and one per model), named by
// the level.
//
// On disk it is a sequential CStream with no file header: every table is a u32 count followed by
// its rows, in the member order of `CGSceneData::AttachToStream`.
// The member offsets below are the CGSceneData offsets that deserialiser fills, so
// each field can be traced back to it.
//
// What is typed is what a placement edit touches: the prop transforms at +816, light positions,
// the scene bounds and the node graph. The box tree (+3328) is typed as well but is not per-prop:
// its leaf ids run 0..N-1, the leaf count matches no placement table, and on several levels most
// +816 positions lie outside every leaf, so moving a prop leaves nothing in it stale. Nested
// sections that no placement edit reaches (GI, shape lists, sound volumes and portals) are walked
// for closure and carried as their exact bytes. The node graph is topology only: parent edges and a name -> slot map.

#include <cstddef>
#include <array>
#include <cstdint>
#include <span>
#include <vector>

#include <echo_contracts.hpp>

namespace echo::codecs {

template <std::size_t N>
using SceneRecord = std::array<u8, N>;

// SGLightParams (BK-L). Names are libr15's SGLightParams::Serialize keys; offsets are the ones the
// PC shader's SGForwardLight packing and the PC SetLight{Color,Intensity,Attenuation} script calls
// read. Units and shading law: our notes. Stock values are the same bytes decoded, so a
// round trip cannot move.
struct SceneLight {
    u32  flags{};                  // bitfield: 0x100000 sun, 0x400000 lit through PunOcc
    u32  kind{};                   // lighttype: 0 point, 1 spot, 2 directional
    u64  maya_light_type{};        // mayalighttype symbol: one constant per kind
    Vec3 position;                 // world, metres
    Vec3 colour;                   // linear RGB; radiance scale is colour * intensity
    f32  intensity{};
    f32  range{};                  // maxrange: hard cutoff, metres (along the axis for a spot)
    f32  fade_range{};             // maxfaderange: where d^-atten_exponent falls to zero
    Vec4 orientation;              // unit quaternion
    f32  cone{};                   // fovy: full spot angle, radians; the shadow frustum, not the shading
    f32  near_plane{};
    f32  far_plane{};
    f32  filter_size{};
    Vec3 direction;                // world, unit: the way the light travels
    f32  cone_cos_inner{};         // penumbra.x: full intensity inside this cosine
    f32  cone_cos_outer{};         // penumbra.y == cos(cone / 2): zero outside this cosine
    f32  falloff{};                // spot: extra cos^falloff
    f32  atten_exponent{};         // attenmethod: distance law d^-n, n in {1, 2, 3}
    u8   unmodelled_70[56]{};      // shadow bias, fades, resolution, offset scale
    f32  offset_start{};           // lightoffsetstart
    f32  offset_dist{};            // lightoffsetdist
    u8   unmodelled_b0[36]{};      // light shaft, air light
    u32  light_mask{};
    i32  shadow_vis_index{};       // rank among the level's shadow spots (kind 1, flag 0x4) in row order, -1 on
                                   // every other row: the light's index into the PVS shadow strings
                                   // Authored rows write -1.
    u32  usage{};                  // 0xDC: 7 on most stock rows, 6 or 4 on the rest. Bit 0 clear: the runtime does not
                                   // add the light, and the stock lightmaps hold its direct light (BAKEMODE.md)
    u8   unmodelled_e0[56]{};
    u64  id{};                     // the name SetLight* script calls find the light by
    u8   unmodelled_120[48]{};
    u32  shadow_mask{};            // ANDed with the view's mask before a directional light's shadow strength
                                   // is raised
    u32  cluster_priority{};       // clustered-list priority bucket; 0 on all stock rows
    u8   unmodelled_158[16]{};
};
static_assert(sizeof(SceneLight) == 360);
static_assert(offsetof(SceneLight, position) == 0x10 && offsetof(SceneLight, colour) == 0x1C
              && offsetof(SceneLight, intensity) == 0x28 && offsetof(SceneLight, range) == 0x2C
              && offsetof(SceneLight, fade_range) == 0x30 && offsetof(SceneLight, orientation) == 0x34
              && offsetof(SceneLight, cone) == 0x44 && offsetof(SceneLight, direction) == 0x54
              && offsetof(SceneLight, cone_cos_inner) == 0x60 && offsetof(SceneLight, falloff) == 0x68
              && offsetof(SceneLight, atten_exponent) == 0x6C && offsetof(SceneLight, offset_start) == 0xA8
              && offsetof(SceneLight, light_mask) == 0xD4 && offsetof(SceneLight, id) == 0x118
              && offsetof(SceneLight, filter_size) == 0x50 && offsetof(SceneLight, shadow_mask) == 0x150
              && offsetof(SceneLight, shadow_vis_index) == 0xD8 && offsetof(SceneLight, usage) == 0xDC && offsetof(SceneLight, cluster_priority) == 0x154);

struct SceneBox {
    Vec3 min;
    Vec3 max;
};
static_assert(sizeof(SceneBox) == 24);

// The 56-byte rows at CGSceneData+816: a rigid transform with a uniform scale. Their positions and
// rotations are bit-identical to CTransformCR init_position / init_rotation for most props (measured
// in placement_codec_tests section C), so a moved prop leaves a stale copy here unless export
// re-derives it.
struct SceneTransform {
    u64  word0{};
    u64  word8{};
    Quat rotation;
    Vec3 position;
    f32  scale{};
    u32  word48{};
    u32  word52{};
};
static_assert(sizeof(SceneTransform) == 56);

// CBoxTree::SNode. A leaf has child0 == 0 and child1 == its object id.
struct SceneBoxNode {
    SceneBox bounds;
    u32      child0{};
    u32      child1{};
};
static_assert(sizeof(SceneBoxNode) == 32);

// SNodeGraph::Parent(u32) [libr15 42036404] reads a vertex's +4 as an index into `edges`, and that
// edge's +0 as the parent's node id, which it maps to a vertex through `vertex_of_node`.
struct SceneNodeVertex {
    u32 word0{};
    u32 parent_edge{};             // 0xFFFFFFFF on a root
    u32 node{};
    u32 reserved{};
};
static_assert(sizeof(SceneNodeVertex) == 16);

struct SceneNodeEdge {
    u32 from_node{};
    u32 word4{};
};
static_assert(sizeof(SceneNodeEdge) == 8);

struct SceneKeyValue {
    u64 key{};
    u64 value{};
};
static_assert(sizeof(SceneKeyValue) == 16);

// A hash-backed table: rows, then a u32 the stream stores after them.
template <class Row>
struct SceneTailedTable {
    std::vector<Row> rows;
    u32              tail{};
};

// SNodeGraph = CGraphT<CVertex, CEdge> (424 bytes in memory), CTable<u32>,
// CMap<CSymbol64, u64>, CTable<u32>, CTable<CSymbol64> [SNodeGraph::Inspect, libr15 25221384].
struct SceneNodeGraph {
    std::vector<SceneNodeVertex>     vertices;
    std::vector<SceneNodeEdge>       edges;
    std::vector<SceneNodeEdge>       edges_by_target;
    SceneTailedTable<u64>            edge_index_a;
    SceneTailedTable<u64>            edge_index_b;
    std::vector<u32>                 vertex_of_node;
    std::vector<u64>                 free_list;
    u32                              graph_words[4]{};
    std::vector<u32>                 table_u32_a;
    SceneTailedTable<SceneKeyValue>  slot_by_name;   // sorted by key; value is a node slot
    std::vector<u32>                 table_u32_b;
    std::vector<u64>                 names;
};

// CGSceneSetsData.
struct SceneSets {
    std::vector<SceneRecord<16>>     table0;
    SceneTailedTable<SceneKeyValue>  index0;
    std::vector<SceneRecord<48>>     table1;
    SceneTailedTable<SceneKeyValue>  index1;
};

struct SceneResource {
    std::vector<SceneLight>          lights;               // +0     CTable<SGLightParams>
    std::vector<SceneRecord<296>>    volumes_56;           // +56    world-space boxes (8 corners)
    std::vector<SceneRecord<120>>    table_112;            // +112
    std::vector<SceneRecord<12>>     table_168;            // +168
    std::vector<u32>                 table_224;            // +224   CTable<u32>
    std::vector<u8>                  irradiance_volumes;   // +280   CGIrradianceVolumesData, verbatim
    std::vector<SceneRecord<168>>    table_696;            // +696
    u32                              word_808{};
    u32                              word_812{};
    std::vector<SceneTransform>      transforms_816;       // +816   prop transforms (see SceneTransform)
    std::vector<u8>                  block_872;            // +872   CMemBlock payload
    std::vector<u8>                  shape_lists;          // +904   SShapeLists, verbatim
    SceneNodeGraph                   node_graph;           // +2008  SNodeGraph
    std::vector<u8>                  sound_volumes;        // +2664  CTableXT<SGSoundVolumeData>, verbatim
    std::vector<SceneRecord<128>>    table_2720;           // +2720
    std::vector<u8>                  sound_portal_groups;  // +2776  CTableXT<SGSoundPortalGroupData>, verbatim
    std::vector<u64>                 symbols_2832;         // +2832  CTable<CSymbol64>
    std::vector<SceneRecord<24>>     table_2888;           // +2888
    u32                              word_2944{};
    u32                              word_2948{};
    SceneBox                         bounds;               // +2952  +/-inf on a level the engine bounds itself
    SceneSets                        scene_sets;           // +2976  CGSceneSetsData
    std::vector<SceneRecord<112>>    table_3216;           // +3216
    std::vector<SceneRecord<32>>     table_3272;           // +3272
    std::vector<SceneBoxNode>        box_tree;             // +3328  CBoxTree
    std::vector<u64>                 symbols_3392[3];      // +3392  three CTable<CSymbol64>
};

Result<SceneResource>   decode_scene_resource(std::span<const u8>);
Result<std::vector<u8>> encode_scene_resource(const SceneResource&);

// Replaces the CGIrradianceVolumesData member (+280) of an encoded scene and keeps every other byte.
// Refuses a scene that does not decode and a block that does not decode as irradiance volumes.
Result<std::vector<u8>> splice_irradiance_volumes(std::span<const u8> scene, std::span<const u8> volumes);

}  // namespace echo::codecs
