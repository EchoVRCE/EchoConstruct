#pragma once
// After Place: what each of the file's materials became, read from the placement's own notes (UI.IMPORT.NO_FAMILY,
// ALPHA_OPAQUE, TRANSMISSION, NORMAL_SCALE) and the materials it created. Nothing here is predicted.

#include <cstddef>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <echo_contracts.hpp>
#include <echo/importers/model_import.hpp>

namespace echo::shell {

// A Material resource the placement created, in the placement's material order.
struct CreatedMaterial {
    u64         key{};   // its resource name
    std::string label;   // its name in the editor
};

enum class MaterialOutcome : u8 { Textured, NoFamily, TextureMissing, PlainColour };

struct ImportedMaterialResult {
    std::string     label;   // the created material's name, else the file's
    u64             key{};   // 0 when the placement kept no record of it
    MaterialOutcome outcome{MaterialOutcome::PlainColour};
    bool            drawn_opaque{};    // UI.IMPORT.ALPHA_OPAQUE or TRANSMISSION
    bool            normal_scaled{};   // UI.IMPORT.NORMAL_SCALE
};

struct ImportResult {
    std::string                         model;
    std::vector<ImportedMaterialResult> materials;   // the file's, then the default material when a part needed it
    std::size_t textured{}, no_family{}, texture_missing{}, plain{}, drawn_opaque{}, normal_scaled{};
    bool        uses_default{};
    std::string line;   // "Imported 'Crate': 3 materials, 2 textured, 1 untextured (...)."
    bool        offer_pick_materials{};
};

// `materials` are the ImportedModel's, as handed to place_imported_model; `uses_default` is true when some submesh
// named no material, so the placement appended the default one. `made` is empty when the placement kept no record.
ImportResult summarize_import(std::string_view model_name, std::span<const importers::ImportedMaterial> materials,
                              bool uses_default, const Status& placed, std::span<const CreatedMaterial> made);

// True when some submesh names no material (or the model has none): the placement adds the default material.
bool import_uses_default_material(const importers::ImportedModel&);

// DropNotes: the summary ignores the placement's notes. QuoteOnly: it matches notes by the quoted name, never the subject.
enum class ImportResultMutant : u8 { None, DropNotes, QuoteOnly };
void set_import_result_mutant(ImportResultMutant) noexcept;

}  // namespace echo::shell
