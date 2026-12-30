#pragma once

// The table-state patches that put a CR table into a level or take it out again, shared by every
// command that adds or removes component rows: the Document's table state and its component-space
// declaration.

#include <echo_contracts.hpp>
#include <echo/document-model/commands.hpp>
#include <echo/codecs/table_edits.hpp>
#include <echo/codecs/tables.hpp>

#include <optional>
#include <span>
#include <string_view>
#include <vector>

namespace echo::codecs {

// The Document's carried state for the table named `type_name`, or null when the level lacks it.
const model::Resource* table_state(const model::Document&, std::string_view type_name);

// The level's component-space declaration with `add` declared and `remove` withdrawn; nullopt when
// that changes nothing. Stock spaces hold capacity == count, and a space that does keeps it.
// `add_at`, when given, is the position each `add` key takes (clamped to the end), so a key put
// back where it was withdrawn restores the declaration exactly; empty appends.
Result<std::optional<model::BodyPatch>> space_patch(const model::Document&, std::span<const u64> add,
                                                    std::span<const u64> remove,
                                                    std::span<const std::size_t> add_at = {});
// Where the component space declares `key`, or nullopt when it does not.
std::optional<std::size_t> space_position(const model::Document&, u64 key);

// The static-instance rows an imported model's placement added (its instance row, its LIGHTUV spans and,
// once no placement of the model stays, its asset row and shaderset run), taken out with the actors in
// `leaving`, so deleting an import restores the tables it found. Stock props keep their rows: those are
// the level's shipped layout, which the stock lighting is keyed by.
Result<std::vector<model::BodyPatch>> withdrawn_import_patches(const model::Document&, std::span<const u64> leaving);

// withdrawn_import_patches as native patches over the static-instance body `si` and the UV pool body `uv`
// (null when the level has none): applied in the s3.4 order they give exactly its bodies. `leaving` is the
// leaving nodeids in document order; those without an SI model are ignored. A fallback means the legacy
// function must run (malformed or ambiguous input, or an SI body the legacy rewrite would reshape oddly).
ProducerResult withdrawn_edits(const model::OpaqueBody& si, const model::OpaqueBody* uv, std::span<const u64> leaving,
                               const PlacementQueries& queries);

// A model a prop was given its own copy of (MATERIALS_SPLITTER §6.3), and the model it was copied from.
struct ModelCopy {
    u64 model{};
    u64 source{};
};
// The static-instance table with an asset row for each copy that lacks one: the source's row, with its
// shaderset run copied to where the stock tables lay out a run for that row. The draw rows are unchanged,
// so the source's lightmap page and its instances' LIGHTUV spans stay valid. nullopt when every copy
// already has a row; MAT.UNIQUE.NO_SOURCE_ROW when a source has none.
Result<std::optional<model::BodyPatch>> copied_model_rows(const model::Document&, std::span<const ModelCopy>);

// The models static props draw that the Document's static-instance table has no asset row for. The engine
// finds a model's shaderset run and lightmap page only through that row, so such a model cannot load.
std::vector<u64> unrowed_placed_models(const model::Document&);

// The component-space declaration an export authors: the Document's, whole. No edit withdraws a table
// the level declares: one whose last row leaves ships with 0 records (the engine's CComponentResource
// load skips its owner loop at count 0), so a delete can never leave a declared system missing.
Result<ComponentSpace> exported_component_space(const model::Document&);

// The JsonConfig assets the Document's CJsonConfigCR rows register.
std::vector<u64> json_config_assets(const model::Document&);
// The JsonConfig assets a CJsonConfigCR file's rows register.
Result<std::vector<u64>> json_config_assets(std::span<const u8> table_bytes);

// Registers JsonConfig `asset` in the export's Document, the way a stock global level does: a
// CJsonConfigCR row named and pointing at `asset`. A row that registers `replaced` is re-pointed;
// otherwise a row goes on `owner`, laid out like `donor`'s first row (`donor` is a stock
// CJsonConfigCR file), and a level without the table gets it, declared in its component space.
Status register_json_config(model::Document&, u64 asset, u64 replaced, ActorId owner, std::span<const u8> donor);

// One row of a CR table, by owner and slot.
struct TableRow {
    ActorId actor{};
    u32     slot{};
};

// The slots a table ends with when `incoming` rows join its `live` ones. Each incoming row enters
// at the slot it asks for; then every actor's rows are gathered into one adjacent run where that
// actor's first live row stands (its first incoming row when it has no live row), keeping order
// otherwise. Stock tables keep each actor's rows adjacent, so on them only rows above an entry
// move; a table already split is mended. Returns the live rows' slots, then the incoming rows'.
std::vector<u32> grouped_slots(std::span<const TableRow> live, std::span<const TableRow> incoming);

}  // namespace echo::codecs
