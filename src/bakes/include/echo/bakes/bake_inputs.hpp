#pragma once

// Gather beside the frozen entry point (BAKE design 4.6, packet BK9a). `gather_bake_inputs` in
// bake.hpp calls the overload below with codecs::material_law; tests pass another law. Gather leaves
// level, map_name, corpus_id and stock_state for the caller, which knows the level; it re-keys after.

#include <optional>
#include <span>
#include <unordered_map>
#include <vector>

#include <echo/bakes/bake.hpp>
#include <echo/codecs/material_law.hpp>

namespace echo::codecs { struct SceneLightTable; }

namespace echo::bakes {

using MaterialLawFn = Result<codecs::MaterialLaw> (*)(std::span<const u8> material_resource_bytes);

// The bake id of the level's backdrop row `mesh_row` (a scene mesh-list row): what a selection names it by.
u64 backdrop_nodeid(u32 mesh_row) noexcept;

Result<BakeInputs> gather_bake_inputs(const model::Document&, LevelSources&, const BakeSettings&, const LightAssignment&,
                                      MaterialLawFn law);

// BAKE_LIGHTS_AUTHORING §6.3: every lowered light as the baker takes it, one per row in row order. `routed` has
// its overrides keyed by output row (remap_overrides). `baked` comes from the Document light each row lowers;
// with no Document lights the rows were lowered from the stored body, and each imports baked.
Result<std::vector<BakeLight>> lowered_bake_lights(const codecs::SceneLightTable&, std::span<const model::SceneLight> doc_lights,
                                                   const LightAssignment& routed);

// The level's lights as lower_scene_lights places them, each routed by `assignment` with its overrides following
// their lights. A Document with neither a scene resource nor lights has none. Info BAKE.OVERRIDE_DROPPED rides.
Result<std::vector<BakeLight>> document_lights(const model::Document&, const LightAssignment&);

// document_lights, with the rows each actor carries (SceneLight::attached_to). Moves do not update it:
// a light-affecting edit reads the document again.
class DocumentLightRig {
public:
    // A failed read leaves the rig empty and not ready.
    Status read(const model::Document&, const LightAssignment&);

    bool                       ready() const noexcept { return ready_; }
    bool                       owns_light(ActorId id) const { return rows_of_actor_.contains(static_cast<u32>(id)); }
    std::span<const BakeLight> lights() const noexcept { return lights_; }
    std::span<const u32>       rows_owned_by(ActorId id) const {
        const auto owned = rows_of_actor_.find(static_cast<u32>(id));
        return owned == rows_of_actor_.end() ? std::span<const u32>{} : std::span<const u32>(owned->second);
    }

private:
    bool                                      ready_{};
    std::unordered_map<u32, std::vector<u32>> rows_of_actor_;   // attached ActorId -> rows
    std::vector<BakeLight>                    lights_;          // one per row
};

// BakeMesh::key: a hash of the geometry the bake reads (positions, normals, tangents, uv0, indices,
// ranges with their materials' keys), so an edited mesh can never reuse a built BLAS. `materials`
// is what the ranges index.
u64 mesh_content_key(const BakeMesh&, std::span<const BakeMaterial> materials);

// Where gather reads the level's resources: the engine type names hashed as the corpus keys them.
inline constexpr std::string_view kMeshType = "CGInstancedModelResourceWin10";
inline constexpr u64 kMeshPayloadBucket = 0xE7A8AB5CEAEF49CBull;
inline constexpr std::string_view kMeshListType = "CGMeshListResourceWin10";
inline constexpr u64 kMeshListPayloadBucket = 0xE642BFB1ABCF76DFull;
inline constexpr std::string_view kSceneType = "CGSceneResourceWin10";
inline constexpr std::string_view kMaterialType = "CGMaterialResourceWin10";
inline constexpr std::string_view kTextureType = "CGTextureResourceWin10";
inline constexpr u64 kTexturePayloadBucket = 0xBEAC1969CB7B8861ull;
inline constexpr std::string_view kShaderSetType = "CGShaderSetResourceWin10";
inline constexpr std::string_view kProbeType = "CGReflectionProbeResourceWin10";
inline constexpr u32 kMaxBakeTextureSize = 256;
// A document cannot read its own level hash (LevelToken has no accessor), so the level's own copy of
// a per-level resource (its reflection probes) is asked for by this name, as the assembler's
// kSelfNamed asks for its own output.
inline constexpr Symbol64 kLevelOwnName{0};

// The level's own light map decodes and no page has a baked texture: a level never baked, or one whose data ships
// no atlas (Quest). False when the light map is missing or does not decode, which the bake refuses on its own.
bool light_map_is_empty(LevelSources&);

// The level's static-instance table gives each of a model's draws a shaderset row: a shaderset asset
// and one of its elements. The element binds every texture the material does not override, and
// "Change material" retargets these rows, so a baked material is the material resource AND its row.
struct ShadersetBinding {
    u64 shaderset{};
    u32 element{};
};

// The engine picks a draw's GI encoding in its pixel shader, which reads slice k*LIGHTUV.z + i with k fixed
// in the bytecode. k (4 or 5) for a stock shaderset element that samples the GI array, else 0.
u8 shader_gi_slices(u64 shaderset, u32 element) noexcept;
// The constant its pixel shader multiplies the mesh's TEXCOORD0 by before every texture fetch; (1, 1) when
// it has none or its fetches disagree. Dyson's lightstrips sample their maps at (u, 2v).
Vec2 shader_uv_scale(u64 shaderset, u32 element) noexcept;
// The UV a material's maps sample at, uv * scale + offset. A shader with a constant TEXCOORD0 scale
// (shader_uv_scale) samples at it and reads no uvtransform; any other material samples through its
// layer0.uvtransform, as the preview's generic path does: scale, then offset. SUVTransform has no rotation,
// and the bake has no clock, so its scrollspeed is not read.
struct BakeUv { Vec2 scale{1, 1}; Vec2 offset{}; };
BakeUv bake_material_uv(const codecs::MaterialResource&, Vec2 shader_scale);
// Where a bake material's maps are fetched for a mesh UV; bake_transport.hlsli's two sites do the same.
Vec2 bake_sample_uv(const BakeMaterial&, Vec2 uv) noexcept;
// BakeMaterial::key: the material's name alone when the draw has no row, else a hash of both.
u64 bake_material_key(u64 material_name, const std::optional<ShadersetBinding>&);
// A Document MaterialEdit's bytes: `stock` (its base's) lowered through the edit, its `textures` named by the
// Document. The preview's material provider and the bake gather both read an edit through this.
Result<std::vector<u8>> lower_document_material_edit(const model::Document&, const model::MaterialEditBody&,
                                                     std::span<const u8> stock);
// The emission a material gives the bake: its glow factor x the map's solved scale (none: 1) x its own
// "Light output (bake)" (none: 1). The glow the shader draws is the factor alone.
Rgb bake_emission(Rgb glow, const Rgb* solved_scale, std::optional<f32> light_output);

// The base_sha a MaterialEditBody records: sha256 of its stock material file. The editor writes it and the export
// refuses an edit whose base no longer hashes to it (MAT.STALE_BASE).
model::Sha256 material_base_sha(std::span<const u8> stock_material) noexcept;
// TextureTint::base_sha: sha256(header || gpu) of the stock texture, its two corpus files (TEX.TINT.STALE_BASE).
model::Sha256 texture_base_sha(std::span<const u8> header, std::span<const u8> gpu) noexcept;

// The textures an element binds by default (0 when it binds none), classified by the shader-input
// vocabulary the renderer uses: the lowest-layer base colour and unqualified emissive map, then the
// shader's slot order. When no input is named a base colour, the renderer takes the first sRGB
// texture among the inputs with no recovered name; `unrecovered` lists those in that same order.
struct ElementTextures {
    u64 base_colour{};
    u64 emissive{};
    std::vector<u64> unrecovered;
};
Result<std::vector<ElementTextures>> shaderset_texture_defaults(std::span<const u8> shaderset_resource);

// Mean linear luminance of a bake texture, decoded as the GI pass samples it.
f32 mean_texture_luminance(const BakeTexture&);

// Per instance: the emitted power of all its LOD tiers over that of its near (occluding) tiers. Stock's
// baker lights from every tier of an emissive placement, while only the near tier is in the bake's
// scene, so the near tier emits for all of them (EMITFIX). 1 where the near tiers emit nothing.
// The power is that of BakeMaterial::own_emission: with the strengths in it, a stronger glow on the near tier would
// shrink its own gain wherever the coarse tiers glow with another material.
std::vector<f32> lod_emission_gains(const BakeInputs&);

}  // namespace echo::bakes
