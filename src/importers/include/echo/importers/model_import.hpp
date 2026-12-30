#pragma once

// File -> Import Model: one model file becomes the mesh bodies one placement draws. GLB, glTF and
// OBJ are read directly; a .blend is first exported to GLB by the user's own Blender
// (blend_bridge.hpp). Every node's world transform is baked into its vertices so the model lands
// as one object with its Blender origin as the pivot. Every submesh keeps its primitive boundary and
// names the file material it draws with; the placing code picks each material's stock row.

#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <echo_contracts.hpp>
#include <echo/document-model/scene_lights.hpp>
#include <echo/foundation/keys.hpp>
#include <echo/importers/mesh/lightmap_uv.hpp>
#include <echo/importers/texture_import.hpp>

namespace echo::importers {

enum class UpAxis : u8 { Z, Y };

struct ModelImportOptions {
    std::filesystem::path file;
    f32                   scale{1.f};     // source units to metres, applied to positions only
    // OBJ only. glTF fixes +Y up and a .blend arrives through glTF, so for those the file decides.
    UpAxis                up{UpAxis::Z};
    std::filesystem::path blender;        // files opened through Blender only; empty = find_blender()
    std::filesystem::path work_dir;       // files opened through Blender only: where the GLB is written; empty = temp
    // true: return before the lightmap unwrap, which runs on its own thread (ImportedModel::lightmap_job)
    bool                  defer_lightmap_uv{false};
    // Separate objects: one part per source object (a node with geometry), named after it, instead of the merged
    // model split only at kMaxPartVertices.
    bool                  separate_objects{false};
    // Keep levels of detail: the _LOD1 and up objects are kept as their own parts (tier in part_lod_tier) instead of
    // left out; place_imported_model makes them the bands of their _LOD0 part. Implies one part per object. A tier missing between _LOD0 and the highest is refused (IMP.MODEL.LOD_GAP).
    bool                  keep_lods{false};
};

// The file types import_model opens, lower case with the dot. The Open dialog's filter, the refusal of any other
// type and the assistant's import job all read this one list.
std::span<const std::string_view> model_file_extensions();
bool                              is_model_file(const std::filesystem::path& file);
// ".glb, .gltf, .obj, .blend and .fbx"
std::string model_file_extensions_text();
// What `file` needs that this PC does not have, as the sentence to show; empty when it needs nothing. A .blend and
// an .fbx open through Blender. import_model refuses with the same sentence.
std::string model_file_needs(const std::filesystem::path& file);

// Stock index buffers are 16-bit, so a mesh resource holds at most this many vertices.
inline constexpr std::size_t kMaxPartVertices = 0xFFFF;

// A texture the source's materials bind, through import_texture with a full mip chain: BC7 sRGB for
// colour, BC5 for a normal map, BC7 for other data.
struct ImportedTexture {
    std::string        name;              // "<image>/<input>"
    u64                content_hash{};    // of the image bytes; texture_resource_key spells it into the resource name
    model::TextureBody body;
};

// The texture's resource key, "<level>/<stem>/tex/<name>/<content_hash>". Keyed on the image bytes, so a reimport whose
// picture changed under the same file name gets a new texture resource and an unchanged picture keeps its own.
Result<keys::MapScopedKey> texture_resource_key(std::string_view level, std::string_view stem, const ImportedTexture& texture);

// A source material. Each binding's `input_name` is the SOURCE input ("basecolor", "normal",
// "metallicroughness", ...) and its texture is unresolved; `binding_textures[i]` indexes `textures`.
// The placing code renames the inputs to the stock shaderset's own and resolves the textures.
// The source's transparency (glTF alphaMode). The placing code draws Mask and Blend with a stock row whose
// stock materials are alpha-tested or translucent, and keeps the material opaque when the level has none.
enum class MaterialAlpha : u8 { Opaque, Mask, Blend };

// What the file itself says about a material, before any stock row is picked.
struct MaterialFileFacts {
    std::string name;                  // the file's own name, "" when it gives none
    std::string base_texture;          // the image it binds as base colour, "" for none
    bool        texture_missing{};     // it binds a base colour image that could not be read
    Vec4        base_colour{1, 1, 1, 1};   // linear, as written
};

struct ImportedMaterial {
    std::string         name;   // the file's name; an unnamed one is named after the first object using it
    MaterialFileFacts   file;
    model::MaterialBody body;
    std::vector<int>    binding_textures;
    MaterialAlpha       alpha{MaterialAlpha::Opaque};
    f32                 alpha_cutoff{0.5f};   // Mask: texels below it are cut
    bool                glass{};        // the file's Transmission on an OPAQUE material: placed see-through, as glass where a row has it
    bool                unlit{};        // KHR_materials_unlit: placed glowing (glow_from_base) when a glowing row fits
    TextureAlpha        base_alpha{};   // an OPAQUE material's base-map alpha: offered as cut out or see-through, never applied
    std::vector<std::string> approximated, dropped;   // the provenance line, in words
    std::vector<Diagnostic>  notes;                   // UI.IMPORT.* notes that need no stock row
};

// A fully transmissive file material's opacity: zero would leave nothing of it but highlights.
inline constexpr f32 kTransmissionOpacity = 0.25f;

// An unlit material on a glowing row: its base colour and base map become the emission and the lit base goes black,
// as Blender's Emission shader imports (the game adds albedo x baked light on top of any glow).
void glow_from_base(ImportedMaterial&);

// The game material a mesh export named a slot after: "emk2:<16 hex>:<name>" (ui::mesh_slot_token), also after
// Blender's renames (a ".001" duplicate suffix, upper-case hex). nullopt for any other name.
std::optional<u64> exported_game_material(std::string_view material_name);

// A mesh export's LOD node "<base>_LOD<n>" (also with Blender's ".001" suffix): its base name and tier.
struct LodNodeName {
    std::string base;
    u32         tier{};
};
std::optional<LodNodeName> lod_node_name(std::string_view node_name);

// Linear base colour of an import with no material: Blender's default 0.8 grey-white (sRGB ~0.906).
// A white 1.0 bakes as a perfect reflector and brightens everything next to it.
inline constexpr f32 kDefaultImportAlbedo = 0.8f;

// The material a submesh without one draws with: base colour kDefaultImportAlbedo, dielectric and
// fully rough, untextured, editable like any imported material.
ImportedMaterial default_imported_material();

// Projects saved before import gave material-less submeshes that default hold submeshes naming no
// material, which Load would read past its material table. Points each one at the Material named
// `name` (added with the default body when the document has none) and returns how many meshes
// changed. Leaves the document untouched when `name` belongs to a resource that is not a material.
std::size_t give_bare_submeshes_the_default_material(model::Document& doc, ResourceNameHash name);

// Projects saved before import unwrapped lightmap UVs hold imported meshes without them, which no
// bake can light. Gives each such mesh a lightmap UV set in place (mesh::ensure_lightmap_uv), from
// the geometry the project stores: the source file may have moved, and the stored mesh is what the
// project draws. A mesh the unwrap cannot chart, or whose split would pass kMaxPartVertices, is left
// as it was and counted in `unlit`.
struct LightmapUvUpgrade {
    std::size_t upgraded{};
    std::size_t unlit{};
};
LightmapUvUpgrade give_imported_meshes_lightmap_uv(model::Document& doc);

class LightmapUnwrapJob;

// A point, spot or sun light the source places (glTF KHR_lights_punctual; a .blend's lights arrive
// that way), in the model's own space, the space `parts` are in. Blender's compat units are the
// engine's: a point or spot of P watts has intensity P / 4 pi, a sun's W/m^2 is its intensity. A light
// the file leaves unbounded gets the range where its irradiance falls to kImportedLightCutoff.
struct ImportedLight {
    std::string        name;
    model::LightFields fields;   // kind, colour, intensity, range = fade range, full cone angles
    Trs                pose;     // its rotation turns +Z onto the direction the light shines
};
// The irradiance the editor's default point light (5 at 8 m) has at its range.
inline constexpr f32 kImportedLightCutoff = 5.f / 64.f;

// One placed source object (a node with geometry), in the converted coordinates.
struct ObjectBox {
    std::string name;
    Aabb        bounds{};
    std::size_t vertices{};
};

// Objects closer than this to the model's main cluster belong to it, whatever the cluster's size.
inline constexpr f32 kDropReach = 10.f;

// The box a placement rests on: grown from the object with the largest box by every object within
// kDropReach, or within the grown box's largest side, of it. A stray object hundreds of metres from the
// rest (an exporter leftover) cannot then lift the model off the surface. `outlying` indexes the rest.
struct DropAnchor {
    Aabb                     bounds{};
    std::vector<std::size_t> outlying;
};
DropAnchor drop_anchor(std::span<const ObjectBox> objects);

// A source object kept by Separate objects: a node with geometry, or a node without any that is the parent of one.
struct ImportedObject {
    std::string name;
    int         parent{-1};   // index into ImportedModel::objects; -1: a top-level object
};

struct ImportedModel {
    std::string                  format;   // "glb", "gltf", "obj" or "blend"
    std::string                  basis;    // what was applied, in words
    std::vector<model::MeshBody> parts;    // each <= kMaxPartVertices vertices
    std::vector<Aabb>            part_bounds;
    Aabb                         bounds{};
    Aabb                         drop_bounds{};   // drop_anchor's box: placed on the surface under the view
    std::vector<std::string>     placement_notes; // outlying objects and skipped LOD tiers, in words
    std::size_t                  vertices{};
    std::size_t                  triangles{};
    std::size_t                  meshes{};
    std::size_t                  materials_ignored{};   // the file's materials no triangle uses
    std::vector<ImportedTexture> textures;
    std::vector<ImportedMaterial> materials;
    std::vector<std::vector<int>> part_submesh_materials;   // [part][submesh] -> materials index, or -1
    // Set only with separate_objects or keep_lods: the file's objects, and per part the object it came from and its
    // level of detail (0 for an object with no _LOD<n> name).
    std::vector<ImportedObject>  objects;
    std::vector<int>             part_object;
    std::vector<u32>             part_lod_tier;
    std::vector<std::string>     material_notes;           // images that could not be imported, in words
    std::vector<ImportedLight>   lights;
    std::vector<std::string>     light_notes;              // source lights not imported, in words
    bool                         has_lightmap_uv{};
    mesh::LightmapUvOrigin       lightmap_uv{mesh::LightmapUvOrigin::None};
    mesh::LightmapUvStats        lightmap_uv_stats;      // Generated only; counts before the part split
    std::string                  lightmap_uv_note;       // why a source set was replaced, or why there is none
    bool                         normals_computed{};
    bool                         tangents_computed{};    // the source had none on some primitive
    bool                         uvs_generated{};        // the source had no texture UVs: box-projected, 1 per metre
    std::vector<std::string>     dropped_attributes;   // present on some primitives only
    // Set while a deferred unwrap is owed. Until finish_lightmap_uv, `parts` are split from the
    // un-unwrapped mesh (for a preview) and the lightmap fields are empty. Dropping the last
    // reference cancels the unwrap.
    std::shared_ptr<LightmapUnwrapJob> lightmap_job;
};

// The import dialog's "In the file" table: one row per material some triangle uses, in `materials` order.
// File-side facts only; what a material became is the placement's to say.
struct ImportMaterialFileRow {
    std::string slot;              // its name in the editor, unique within the model
    std::string file_material;     // the file's own name, "" when it gives none
    std::string base_texture;      // texture file name, "" for none
    bool        texture_missing{}; // the file names a texture that is not there
    Vec4        base_colour{1, 1, 1, 1};
};
std::vector<ImportMaterialFileRow> import_material_rows(const ImportedModel&);   // on Load / Reload only

namespace detail {
enum class RowsMutant : u8 { None, IndexLabels };   // IndexLabels: slots read "Slot <n>"
void set_rows_mutant(RowsMutant) noexcept;
}  // namespace detail

// True when no unwrap is owed or the owed one has finished.
bool lightmap_uv_ready(const ImportedModel& model);
// Waits for the owed unwrap and takes its parts, bounds and lightmap fields: byte for byte what
// import_model gives without defer_lightmap_uv. False when it was cancelled; `model` is unchanged.
bool finish_lightmap_uv(ImportedModel& model);
void cancel_lightmap_uv(ImportedModel& model);

// True for formats whose file declares its up axis: all but .obj.
bool format_declares_up_axis(const std::filesystem::path&);

Result<ImportedModel> import_model(const ModelImportOptions&);

}  // namespace echo::importers
