#pragma once
// B6: sound, ambient sound, particle effect, billboard, decal and texture override cards. The writers and picker
// sources are exposed so tests drive the same code the cards run.
#include <ui/inspect.hpp>
#include <echo/document-model/particle_params.hpp>
#include <echo/importers/effect_catalog.hpp>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace echo::ui::inspect::media {

// A vector or quaternion the codec stores as separate float leaves ("position.x", ...). The card shows one row.
struct SplitRow {
    std::string_view                 type_name;   // registry name without the Win10 suffix
    std::span<const std::string_view> leaves;     // 3 (vector) or 4 (quaternion x, y, z, w)
    FieldSpec                        spec;        // widget, label, unit and range of the combined row
};

// Stages every leaf and commits one undo entry. False (nothing staged) when a leaf is not a field of the component.
bool write_split(EditContext&, std::span<const std::string_view> leaves, std::span<const f32> values,
                 std::string_view label);

std::span<const SplitRow> split_rows();

// Picker contents: every distinct non-empty value the named fields hold anywhere in the level, named through the
// name table, most used first.
void level_values(const model::Document&, const NameTable&, std::span<const std::string_view> fields,
                  std::vector<SymbolItem>& out);
std::span<const std::string_view> texture_fields();
std::span<const std::string_view> effect_fields();
std::span<const std::string_view> transform_fields();

// The particle card's Look group: every input the effect takes, in its order, then every stored override it does
// not list. A row shows the override when one is stored, else the effect's default.
struct LookRow {
    model::particle::EffectParam value;
    std::string                  label;
    bool                         colour{};
    bool                         overridden{};
};
std::vector<LookRow> look_rows(const importers::StockEffect*, std::span<const model::particle::EffectParam> stored);
// One History step. Refused with PARTICLE.NO_INPUT when the effect does not take the input and no override of it
// is stored (an unknown effect takes only its stored overrides).
Status write_param(EditContext&, const importers::StockEffect*, const model::particle::EffectParam&, std::string_view label);
// Erases the stored override, so the effect's own value applies again. One History step; nothing when none is stored.
Status reset_param(EditContext&, Symbol64 name, std::string_view label);
// The Effect picker's catalog rows (the level's own come first): every stock effect not already in `out`.
void add_stock_effects(const importers::EffectCatalog&, std::vector<SymbolItem>& out);

// Every frame: polls the Decal card's Import image... job, so its one undo step lands even while the card is not drawn.
void tick_texture_import(EditorController&);

// Must-fail levers for particle_card_tests.
inline bool g_mutant_param_commit_per_channel = false;   // a colour write commits each channel on its own
inline bool g_mutant_param_skip_input_check = false;     // write_param accepts an input the effect does not take

}  // namespace echo::ui::inspect::media
