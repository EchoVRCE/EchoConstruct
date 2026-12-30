#pragma once
// BACKDROP2: a backdrop piece's material swap lands in two files. The level's scene gains a +2832 material name and a
// +2888 shaderset-instance row {shaderset, material, element, material row} for each swap no stored row already names,
// and the scene mesh list points the piece's draw at that row (+40 the material row, +44 the instance row).
// Both the preview and the export plan from the same stored tables, so they agree on every row index.
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include <echo/codecs/meshlist_resource.hpp>
#include <echo/codecs/scene_resource.hpp>
#include <echo_contracts.hpp>

namespace echo::codecs {

struct BackdropMaterialRows {
    std::vector<u64>             symbols;     // the scene's +2832 table with the swaps' materials
    std::vector<SceneRecord<24>> records;     // its +2888 table with the swaps' rows
    std::vector<u32>             record_of;   // per swap, in input order: the +2888 row it draws with
};

BackdropMaterialRows plan_backdrop_material_rows(std::span<const u64> symbols, std::span<const SceneRecord<24>> records,
                                                 std::span<const model::BackdropMaterial> swaps);

// The scene's +2832 and +2888 tables become the plan's. No swap leaves the scene as it is.
void add_backdrop_material_rows(SceneResource& scene, std::span<const model::BackdropMaterial> swaps);

// Points the first draw over each swapped piece at its planned row and empties the piece's other material passes, so
// the piece draws once, in the new material. `decoded` is `header` decoded. Returns the swaps' pieces that name no draw.
std::vector<model::BackdropPiece> swap_meshlist_materials(std::vector<std::uint8_t>& header, const MeshListResource& decoded,
                                                          const BackdropMaterialRows& plan,
                                                          std::span<const model::BackdropMaterial> swaps);

// XLEVEL X4: another level's backdrop grafted onto a blank map. The donor's draws name rows of the donor's scene; the
// capture keeps the rows they use by value, and the graft plans them into the target scene the way swaps are planned.

// Refuses (nullopt, `error` set) a draw slot past the donor's +2888 table, and a draw whose +40 material is not its
// +44 row's material.
std::optional<model::BackdropSource> capture_backdrop_source(std::string level, const MeshListResource& donor,
                                                             std::span<const u64> symbols, std::span<const SceneRecord<24>> records,
                                                             std::string& error);

// The tables with the source's rows; `record_of` is per source row. Emit, preview and export add these rows before
// the material swaps' rows, so a swap on a grafted piece plans against the same tables everywhere.
BackdropMaterialRows plan_backdrop_source_rows(std::span<const u64> symbols, std::span<const SceneRecord<24>> records,
                                               const model::BackdropSource& source);
void add_backdrop_source_rows(SceneResource& scene, const model::BackdropSource& source);

// Points every draw of the donor's list at its planned rows (+40 the material row, +44 and +48..+60 the instance rows)
// and clears every mesh row's lightmap page and set (+132/+136): they index the donor scene's lightmap table. False,
// with nothing written, when `decoded` does not have the source's mesh rows and draws.
bool repoint_meshlist_draws(std::vector<std::uint8_t>& header, const MeshListResource& decoded, const model::BackdropSource& source,
                            const BackdropMaterialRows& plan);

}  // namespace echo::codecs
