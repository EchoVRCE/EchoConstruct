#pragma once
// Stock materials as a level can bind them, for the material picker and for imported models.
//
// A static prop draws with the (shaderset, element) rows the level's static-instance table keys by
// its MODEL, so a choice here applies to every prop in the level that draws that model. The
// element's own shader inputs say what it can take: an input a material may override
// (engineresource == 0) is where an imported texture goes, by the input's own name.
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include <echo/importers/model_import.hpp>
#include <echo/importers/palette_index.hpp>
#include <echo/importers/resource_catalog.hpp>
#include <echo/codecs/mesh_resource.hpp>
#include <echo/renderer/material_scene.hpp>
#include <ui/names.hpp>

#include <echo/codecs/material_author.hpp>

namespace echo::ui {

// One stock material's pass state, copied whole onto an imported material that takes its place.
struct StockTemplate {
    u64 material{};   // the stock material's key
    u16 mattype{};
    u16 blendmode{};
    u32 flags{};      // bit 9 left out: it follows the texture map
};

struct StockMaterial {
    importers::ShadersetRow row;
    u32  uses{};            // rows of the level's table that bind it
    u64  base_input{};      // overridable inputs by role; 0 when the element has none
    u64  normal_input{};
    u64  data_input{};      // specular / packed surface data
    u64  base_texture{};    // the element's default base-colour texture, for the thumbnail
    u16  layers{};          // the element's shader layers (its inputs' highest layer + 1)
    bool glow{};            // codecs::row_glows: an authored emission draws and bakes
    bool lit{};             // reads the baked lightmap (row_gi_slices > 0)
    bool translucent{};     // its stock materials include alpha-blended ones in the transparent pass
    bool cutout{};          // its stock materials include alpha-tested ones
    // The most common pass state among the row's stock materials that draw alpha-blended / alpha-tested,
    // read from the stock files; unset when stock_materials had no stock reader or no such material.
    std::optional<StockTemplate> blend_template;
    std::optional<StockTemplate> mask_template;
    std::optional<StockTemplate> glass_template;   // the most common glass (blend 12) state among the blended ones
    std::vector<u64> models;   // the models whose table rows bind it, in table order
    std::string label;
};

using ShadersetBytes = std::function<bool(u64 shaderset, std::vector<u8>& out)>;

// Every row of the level's table whose shaderset decodes, most used first. With `stock` (reads the
// level's stock model headers and materials) each row also gets its blend and mask templates, and
// translucent / cutout then mean a template exists; without it they come from the stock class table.
Result<std::vector<StockMaterial>> stock_materials(const model::Document&, const ShadersetBytes&,
                                                   const codecs::StockFileRead& stock = {});

// The vertex elements an import's meshes really feed, in the exported layout: COLOR_0/1 only when every part has
// vertex colours, TANGENT only when every part has tangents. Empty when the layout cannot be built.
std::vector<codecs::MeshVertexElement> imported_vertex_elements(std::span<const model::MeshBody> parts);

// F11 §4.8: other levels' rows for a see-through import when no level row draws its class. Each catalog material
// whose stock header is alpha-blended (`blend`) or alpha-tested gives each of its rows that passes the gates a
// cross-level swap uses: gi_k equal to `level_k` (or a row that reads no GI), and a VS whose inputs `layout` feeds.
// One entry per row, with the most common pass state of its qualifying stock materials as the template; rows without
// an overridable base colour are left out; most levels first.
std::vector<StockMaterial> catalog_candidates(const importers::ResourceCatalog&, const codecs::StockFileRead&, const ShadersetBytes&,
                                              std::span<const codecs::MeshVertexElement> layout, u8 level_k, bool blend);

namespace detail {
// The M3 must-fail seams (importers::detail::ImportFixMutant), for the controller.
bool import_catalog_disabled() noexcept;
bool import_shares_texture_resource() noexcept;
}  // namespace detail

// The family an imported material fits best: for a Mask or Blend material only rows with a stock mask / blend template
// when the list has any, then an overridable base colour, then for an emitter a row that
// glows (lit first), then a normal and a
// data input when the material brings them; ties go to the more used row. nullopt when no row can
// take a base colour texture at all.
std::optional<std::size_t> closest_family(std::span<const StockMaterial>, const importers::ImportedMaterial&);
// Whether the row's own materials have a base colour an author can set.
bool takes_colour(const StockMaterial&);
// UI.IMPORT.TEXTURE_ALPHA's sentence, shared by the import note and the Info finding.
std::string texture_alpha_sentence(std::string_view material, bool cut_out);

// The lit row (one that samples the GI array) an imported material drawn by `current` moves to, so the game lights it
// from the bake: a row with an overridable base colour that glows as `current` does and has a blend or mask template
// when the material's pass needs one, then a normal and a data input where the material binds `current`'s; ties go
// to the more used row. nullopt when no lit row qualifies.
std::optional<std::size_t> closest_lit_family(std::span<const StockMaterial>, const StockMaterial& current, const model::MaterialBody&);
// The material's textures moved from `from`'s base, normal and data inputs to `to`'s (the emissive map keeps its
// name); a binding `to` has no input for, and a row param `to`'s family lacks, is dropped.
model::MaterialBody rebind_family(const model::MaterialBody&, const StockMaterial& from, const StockMaterial& to);

// Renames the material's source inputs to the family's own and sets its pass: a Blend material on a row with a blend
// template or a Mask material on a row with a mask template takes that stock pass state (mattype, blendmode, flags but
// bit 0, which stays the file's doubleSided), keeping only its own textures, colour, opacity and cutoff; else opaque:
// no (row, pass) is written that no stock material uses (D4). The file's normalTexture.scale goes to the row's
// normalmap.intensity, else a sentence in `notes`. A binding the family has no input for is dropped, with its entry in
// `binding_textures`. Returns a warning naming the material when its transparency had to be dropped.
std::optional<std::string> bind_to_family(importers::ImportedMaterial&, const StockMaterial&, std::vector<std::string>* notes = nullptr);

// What the picker calls each material, in order, from names the recovery ledger gives: its
// base-colour texture's name, else the first named model that draws it, else its shaderset's name
// and element. A row with none is "Unnamed material <n>", numbered down the list; a name is never
// guessed.
std::vector<std::string> material_names(std::span<const StockMaterial>, const NameTable&);

// What kind of shader the material is, from its element's inputs: "2 layers, normal map".
std::string material_hint(const StockMaterial&);

}  // namespace echo::ui
