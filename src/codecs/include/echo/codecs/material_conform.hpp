// src/codecs/include/echo/codecs/material_conform.hpp
#pragma once
#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <utility>
#include <vector>
#include <echo/codecs/material_family.hpp>
#include <echo/codecs/material_resource.hpp>
#include <echo_contracts.hpp>   // Result, Status, model::MaterialBody
namespace echo::codecs {
struct ConformLoss {                       // every count feeds the finding text
    std::uint32_t carried = 0;             // own constants applied as params
    std::uint32_t refused_unknown = 0, refused_size = 0, refused_toggle = 0, refused_range = 0;
    std::vector<std::uint64_t> lost_inputs;          // own texture inputs the row draws nothing from (sorted)
    std::vector<std::pair<std::uint64_t, std::uint64_t>> moved_inputs;   // own input -> row input, by role
    std::uint32_t stand_in_inputs = 0;     // row inputs filled by the authoring path's map, not by the project
    bool          flags_from_row = false;  // own coupled flag bits differ from the row's word
    std::uint32_t row_free_bits = 0;       // own kRowFreeFlagBits written back over the row's word (F7)
};
struct MaterialConform { MaterialResource resource; ConformLoss loss; };
// Decodes `own` into a MaterialBody (OwnLook) and builds the PC material with material_resource_from_body on `family`.
// Postcondition: material_constants_refusal(result, family) == nullopt, else MAT.CONFORM.POSTCONDITION.
Result<MaterialConform> conform_material_to_family(const MaterialResource& own, const MaterialFamily& family);
// The pairs the export checks: for each static-instance asset (in table order, then asset order) and each run row r,
// (model, placing, r, header row r's material, shaderset, element). `placing` counts that model's placements in the
// order met, so (model, placing, row) is today's check_materials iteration order. Sorted by (model, placing, row).
// Frozen bad-input behaviour (F3):
// - a table that does not decode (decode_static_instance_resource) gives no pairs; the caller keeps its own refusal
//   (the export refuses EXPORT.MODEL.STATIC_INSTANCES, the stage ignores it);
// - a model whose lookup is nullopt, or whose header fails model_load_facts, gives no pairs;
// - row r is used only when r < asset.shaderset_row_count, first_shaderset + r < the table's shaderset rows,
//   r < facts.shaderset_materials.size() and facts.shaderset_materials[r] < facts.materials.size().
// The export calls it once and, per model that passed check_model_load, checks that model's pairs in order (so a model
// refused earlier is not checked, as today). The stage uses every pair.
struct DrawnMaterialRow { std::uint64_t model; std::uint32_t placing; std::uint32_t row; std::uint64_t material; std::uint64_t shaderset; std::uint32_t element; };
using HeaderLookup = std::function<std::optional<std::span<const std::uint8_t>>(std::uint64_t model)>;
std::vector<DrawnMaterialRow> drawn_material_rows(std::span<const std::span<const std::uint8_t>> static_instance_tables,
                                                  const HeaderLookup& header);
// Mutants, codecs style (precedent g_mutant_look_from_scalars).
inline bool g_mutant_conform_raw_defaults = false;   // skip the body path: raw family blob (the Rev 1 defect)
inline bool g_mutant_conform_no_role_map  = false;   // keep only same-name bindings and stop listing lost inputs
inline bool g_mutant_conform_drop_free_bits = false; // skip the F7 write-back: the row's word only
}
