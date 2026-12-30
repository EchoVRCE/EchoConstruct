// src/codecs/include/echo/codecs/model_conform.hpp
#pragma once
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <vector>
#include <echo/codecs/mesh_encoder.hpp>   // MeshBlobPair, DynamicInstancing, mesh_image_from_body
#include <echo_contracts.hpp>             // Result, model::MeshBody
namespace echo::codecs {
enum class ModelTier : std::uint8_t { FlagRewrite, Reauthor, StandIn };
struct ModelConversion {
    ModelTier tier{};
    MeshBlobPair files;                          // header and gpu; for FlagRewrite the gpu is the input, unchanged
    std::vector<std::uint64_t> material_names;   // the slot table the result carries
    std::string lost;                            // what the tier drops (LOD tiers, residue words, geometry), for the finding
    std::uint32_t from_flags = 0, to_flags = 0;  // FlagRewrite only (the first rewritten row; one entry per row is reported)
    bool rows_to_movable = false;                // FlagRewrite on a dynamic model: every header shaderset row := movable_row
};
struct ModelConformInput {
    std::span<const std::uint8_t> header, gpu;
    bool dynamic = false;                                // drawn by a CInstanceModelCR row
    std::optional<DynamicInstancing> movable_row;        // required when dynamic: the caller's lit_movable_source(...)->row
    std::uint32_t fallback_rows = 1;                     // shaderset-row count when the header does not walk (the SI run's count)
    std::vector<std::uint64_t> fallback_materials;       // per row, when the header does not walk
    // Material slot per header shaderset row; empty = keep the header's. Set by the stage when one index must split (C3).
    std::vector<std::uint64_t> row_materials;
};
// F1: a decoded pair as the editor's authoring body, so T2 can re-author it through mesh_image_from_body.
struct DecodedModelBody {
    model::MeshBody            body;                     // near tier only; submesh i = the i-th draw of the near tier
    std::vector<std::uint64_t> material_names;           // the header's slot table, unchanged
    std::vector<std::uint32_t> submesh_material_index;   // draw i's material index (+40)
    std::string                lost;                     // tiers past the near tier, vertex sets past uv0/uv1/colour0, residue words
};
// Refuses MODEL.CONFORM.DECODE (MeshResourceReader::decode fails), MODEL.CONFORM.ROWS (submesh count != the header's
// shaderset-row count, or a material index past the table). Never reads anything but its two spans.
Result<DecodedModelBody> mesh_body_from_resource(std::span<const std::uint8_t> header, std::span<const std::uint8_t> gpu);
// T1 static, when the header's only load failure is MESH.LOAD.MESH_WORD at +100: the nearest stock word with the row's
// format signature, +880 class, lightmap state and +128..+148 words, kept-bits first, supported by >= 5 models.
// T1 dynamic (F1), when the only load failure is MESH.LOAD.MESH_WORD at +100 AND the table's row for (signature,
// dynamic, unlightmapped, the row's class words) holds the movable word mesh_image_from_body writes for a
// DynamicInstancing row with >= 5 models AND every other word that path determines for a dynamic row (draw word, +880)
// already equals the header's: +100 := that word, every header shaderset row := movable_row.
// T2, when the pair decodes and T1 does not apply or row_materials is set: mesh_body_from_resource, then
// mesh_image_from_body (submesh_material_index, or row_materials resolved into the slot table; dynamic via movable_row),
// then author_mesh_resource. Any refusal on the way goes to T3, and `lost` names its code.
// T3, otherwise: one box per shaderset row at that row's mesh AABB (unit box when unknown), same row count, same
// per-row material. Postcondition: model_load_facts ok, shadersets == the input's row count.
Result<ModelConversion> convert_model(const ModelConformInput&);
std::uint64_t vertex_format_signature(std::span<const std::uint8_t> format_bytes);   // FNV-1a 64
inline bool g_mutant_mesh_flags_modal       = false;   // T1 always writes 0x40821 (keeps no Quest bit)
inline bool g_mutant_no_model_convert       = false;   // convert_model returns the input unchanged as T1
inline bool g_mutant_stand_in_off           = false;   // T3 refuses instead of building boxes
inline bool g_mutant_stand_in_one_row       = false;   // T3 builds one row whatever the input's count (H5)
inline bool g_mutant_body_first_draw_only   = false;   // mesh_body_from_resource keeps draw 0 only (H6)
}
