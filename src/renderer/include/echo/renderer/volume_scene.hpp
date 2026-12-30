#pragma once
// The preview's irradiance-volume binding (BK13b): every drawn DYNAMIC placement is lit from the
// level's irradiance volume nearest to it, chosen as the engine does (baked_gi.hpp select_volume) and
// sampled with the BK8a law (volume_law.hlsli).
//
// A static instance draws through CGInstancedModel, whose draw builder hands
// over no volume table, so the draw is built on the engine's default irradiance set
// ("Default 3D Texture", 1x1x1 R8G8B8A8_UNORM 0) and,
// for a placement without a lightmap row, the default lightmap set (+5552: "gi_lightmap_default").
// Both decode to E = 0. The exception is a volume-lit static: CStaticInstanceModelCS
// init draws a CStaticInstanceModelCR row whose actor is in the level table's actor
// set and whose model is a `resource_map` key through an instanced-model entry for the mapped model,
// flagged +516. The engine then queries ONE volume per flagged entry
// at its sphere +472, the union of its instances' spheres taken in
// row order, and binds it to every draw of the entry.
//
// What the engine does: a dynamic model component queries once per update at its
// WORLD bounding sphere (component +2160, the sphere it frustum-tests; one pick
// per level) and binds that volume's textures to every draw of the
// model. The preview's query point is the world image of the centre of the
// model's drawn geometry box: the engine's sphere centre when the sphere is that box's.
#include <array>
#include <span>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <echo/document-model/document.hpp>
#include <echo/renderer/baked_gi.hpp>
#include <echo/renderer/look_constants.hpp>
#include <echo/renderer/mesh_scene.hpp>
#include <echo/renderer/scene.hpp>

namespace echo::render {

struct LightmapProvider;

inline constexpr u32 kNoVolume = 0xFFFFFFFFu;
// A drawn static placement outside a volume-lit entry: the engine's all-black default irradiance.
inline constexpr u32 kDefaultIrradiance = 0xFFFFFFFEu;
// Four k_irradiance textures per volume in a fixed descriptor table: 24 volumes keep the scene
// pass inside resource-binding tier 1's 128 SRVs per stage. A level with more is refused whole,
// never cut: dropping volumes would change which one the engine's rule picks.
inline constexpr u32 kMaxPreviewVolumes = 24;
inline constexpr u32 kVolumeTexturesPerVolume = 4;

struct VolumeTexture3d {
    u32             width{}, height{}, depth{};
    u32             dxgi_format{};
    std::vector<u8> texels;   // mip 0, rows tightly packed, x fastest
};

// A baked shadow volume (BC4_UNORM 3-D, level 0, at its stored block-padded size) decoded to its .r
// values, x fastest. The GPU reads every volume's pair from one atlas (build_volume_scene).
struct ShadowVolume3d {
    u32              width{}, height{}, depth{};
    std::vector<f32> values;
};

struct VolumeScene {
    std::string why;                                          // empty when the term runs
    std::vector<VolumeCandidate>                   candidates;   // stock order
    std::vector<std::array<VolumeTexture3d, 4>>    textures;     // k_irradiance_0..3 per volume
    std::vector<std::array<ShadowVolume3d, 2>>     shadows;      // dirshadow, lightshadow per volume
    VolumeTexture3d                                shadow_atlas; // R32G32_FLOAT: (dirshadow, lightshadow)
    std::vector<std::array<f32, 4>>                shadow_boxes; // per volume: interior z origin, then w, h, d
    LinearRgb world_ambient_irradiance;                        // perframecb @48
    f32       ggx_irradiance_intensity{};                      // perframecb @864
    // Model asset -> drawn-geometry box centre, one map per resource kind: a static and a dynamic
    // asset may share a symbol and never share geometry.
    std::unordered_map<u64, Vec3> static_centre;               // CGMeshResource assets
    std::unordered_map<u64, Vec3> dynamic_centre;              // CGMeshListResource assets
    // The level table's volume-lit statics (see above): model -> the entry it draws in, the actor
    // set that admits a row, and each static model's box half-diagonal (the sphere radius).
    std::unordered_map<u64, u64>  static_entry_of_model;
    std::unordered_set<u64>       static_entry_actors;
    std::unordered_map<u64, f32>  static_radius;
    std::unordered_map<u64, std::vector<u32>> static_entry_placements;   // entry -> placements, row order
    std::vector<u32> placement_volume;                         // per SceneData placement: a volume,
                                                               // kDefaultIrradiance or kNoVolume
    u32 placements_lit{};                                      // placements with a volume
    std::vector<Diagnostic> diagnostics;
    u64 uploaded_fnv1a{};                                      // of the irradiance textures as the preview uploaded them (it frees them)

    bool active() const noexcept { return why.empty() && !candidates.empty(); }
};

// k_world_ambient_irradiance and k_ggx_irradiance_intensity from the Document's post-process
// settings; false (with why) when it has none.
bool document_volume_look(const model::Document&, LinearRgb& ambient_irradiance, f32& ggx_intensity, std::string& why);

// The stock volumes (the level's CGSceneResource +280 block) and their k_irradiance textures, then
// every placement bound. Inactive, with `why`, when the level has no volume or they do not load.
// FNV-1a over every volume's k_irradiance texels in order: the value upload_volumes records.
u64 volume_texels_fnv1a(const VolumeScene&);
VolumeScene build_volume_scene(const model::Document&, const SceneData&, const MeshScene&, LightmapProvider&);

// The world point a placement queries: its world transform applied to its model's centre.
// False for a placement that draws no geometry (markers take no lighting).
bool volume_query_point(const VolumeScene&, const SceneData&, std::size_t placement, Vec3& out) noexcept;

// Reads the volume-lit entries from a CGStaticInstanceResourceWin10 table; false when it does not
// decode. A static outside them keeps kDefaultIrradiance.
bool read_static_volume_entries(VolumeScene&, std::span<const u8> static_instance_table);

// Recomputes every placement's volume (after a rebuild) or one (after a move). The single form
// returns true when that placement's volume changed.
void bind_volume_placements(VolumeScene&, const SceneData&, const MeshScene&);
bool rebind_volume_placement(VolumeScene&, const SceneData&, std::size_t placement) noexcept;

}  // namespace echo::render
