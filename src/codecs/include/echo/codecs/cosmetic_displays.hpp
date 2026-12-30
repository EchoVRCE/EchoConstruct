#pragma once

// CR15NetCustomizationCR (128-byte rows, each heading a slot table) and CR15HeraldryCR (112-byte rows):
// the components through which the game dresses a player body or a lobby display with cosmetics. The
// editor carries both files as stock bytes; this codec names their fields so the Inspector can show
// them read only (F16 P0). Nothing here edits a row.
//
// On disk: a table descriptor, the rows, then (customization only) each row's slot entries in row order.
//
// What the stock data shows (tests/cosmetic_display_main.cpp checks each on every stock file):
//   model fields  names of the actor's model components the game dresses: body, left and right bracer,
//                 backpack; kNoSymbol when the actor has no such part (arena displays dress only the backpack)
//   slots         (cosmetic slot, default item) pairs: pattern, decal, tint, tint_alignment_a and _b, each
//                 with its catalog default; a row with component_flags 1 (the menu levels) has none and no models
//   parts         the heraldry's name-text component, then the targets the banner draws into: decal, number,
//                 pattern, mask, border, title, pip; kNoSymbol when unused
//   priority (+64, i32) and modelloadtime (+68, f32): named by SR15NetCustomizationCD::SProperties::Inspect
//                 (CHASSIS_RE.md section 3)
//   heraldry value_20 (+32) and value_28 (+40): roles not established; carried as stored.

#include <array>
#include <optional>
#include <span>
#include <string_view>
#include <unordered_map>
#include <vector>

#include <echo_contracts.hpp>

namespace echo::codecs {

inline constexpr u64 kNoSymbol = ~0ull;

struct CrRowHead {
    u64 name{};          // the instance name
    u64 actornodeid{};   // the owning actor
    u16 actorid{};
    u16 numpooled{};
    u32 lookup_flags{};
    u32 component_flags{};
    u32 pad{};
};
static_assert(sizeof(CrRowHead) == 32);

// The descriptor words a table keeps besides its rows: its size is entry size * capacity and its pointers are 0.
struct CrTableState {
    u32 alignment{};
    u32 flags{};
    u64 grow_chunk{};
    u64 capacity{};
};

struct CosmeticSlot {
    u64 slot{};           // pattern, decal, tint, ...
    u64 default_item{};   // the catalog item shown until a player's own item replaces it
};
static_assert(sizeof(CosmeticSlot) == 16);

struct CustomizationRow {
    CrRowHead                 head;
    u64                       body_model{kNoSymbol};
    u64                       left_bracer_model{kNoSymbol};
    u64                       right_bracer_model{kNoSymbol};
    u64                       backpack_model{kNoSymbol};
    i32                       priority{};
    f32                       model_load_time{};
    CrTableState              slot_table;
    std::vector<CosmeticSlot> slots;
};

struct CustomizationFile {
    CrTableState                  rows_table;
    std::vector<CustomizationRow> rows;
};

inline constexpr std::size_t kHeraldryParts = 8;

struct HeraldryRow {
    CrRowHead                       head;
    u64                             value_20{};
    u64                             value_28{};
    std::array<u64, kHeraldryParts> parts{};   // in heraldry_part_label order
};
static_assert(sizeof(HeraldryRow) == 112);

struct HeraldryFile {
    CrTableState             rows_table;
    std::vector<HeraldryRow> rows;
};

std::string_view heraldry_part_label(std::size_t part) noexcept;

Result<CustomizationFile> decode_customization_cr(std::span<const u8>);
Result<std::vector<u8>>   encode_customization_cr(const CustomizationFile&);
Result<HeraldryFile>      decode_heraldry_cr(std::span<const u8>);
Result<std::vector<u8>>   encode_heraldry_cr(const HeraldryFile&);

// A display's edited slot defaults (F16 P1): the slot kind and the catalog item shown in it. They ride on the
// owner's actor-extras row (registry::kFieldCosmeticSlots) and replace the stock default at export.
struct SlotDefaultEdit {
    u64 slot{};
    u64 item{};
};
using SlotDefaultEdits = std::unordered_map<u64, std::vector<SlotDefaultEdit>>;   // by owner nodeid

std::vector<u8>                             encode_slot_default_edits(std::span<const SlotDefaultEdit>);
std::optional<std::vector<SlotDefaultEdit>> decode_slot_default_edits(std::span<const u8>);

// `edits` set into every row whose owner has edits: each edit replaces the default of the row's slot of that kind,
// so the file keeps its size and layout. `applied` counts the slots changed; an edit naming a slot kind the row
// lacks changes nothing.
void apply_slot_default_edits(CustomizationFile&, const SlotDefaultEdits& edits, std::size_t* applied = nullptr);

// F16 CUST: the row fields a map author edits, in row order. The models are instance names of the owner's model
// components (kNoSymbol for none); priority and modelloadtime are the engine's two per-row scalars.
enum class CustomizationField : u32 { ChassisModel, LeftBracerModel, RightBracerModel, BoosterModel, Priority, ModelLoadTime };
inline constexpr std::size_t kCustomizationFieldCount = 6;
inline constexpr i32         kCustomizationPriorityMin = 1;   // the stock range; the engine's own bound is not read yet
inline constexpr i32         kCustomizationPriorityMax = 10;
inline constexpr f32         kCustomizationLoadTimeMax = 60.0f;

std::string_view customization_field_name(CustomizationField) noexcept;   // the engine's JSON name: "chassismodel"...
bool             customization_field_is_model(CustomizationField) noexcept;

// One edited field: a model symbol, an i32 or an f32, as the 64-bit word `customization_field_bits` reads.
struct CustomizationEdit {
    CustomizationField field{};
    u64                bits{};
};
using CustomizationEdits = std::unordered_map<u64, std::vector<CustomizationEdit>>;   // by owner nodeid

u64  customization_field_bits(const CustomizationRow&, CustomizationField) noexcept;
void set_customization_field_bits(CustomizationRow&, CustomizationField, u64 bits) noexcept;
u64  priority_bits(i32) noexcept;
u64  load_time_bits(f32) noexcept;

std::vector<u8>                               encode_customization_edits(std::span<const CustomizationEdit>);
std::optional<std::vector<CustomizationEdit>> decode_customization_edits(std::span<const u8>);

// `edits` set into every row whose owner has edits; the file keeps its size and layout. `applied` counts the fields
// changed.
void apply_customization_edits(CustomizationFile&, const CustomizationEdits& edits, std::size_t* applied = nullptr);

// Must-fail lever for cosmetic_display_tests: the encoder writes the two bracer fields swapped. Production never sets it.
void set_customization_swap_bracers_for_test(bool) noexcept;
// Must-fail lever: apply_slot_default_edits changes nothing. Production never sets it.
void set_slot_edits_ignored_for_test(bool) noexcept;
// Must-fail lever for f16cust_tests: apply_customization_edits changes nothing. Production never sets it.
void set_customization_edits_ignored_for_test(bool) noexcept;

}  // namespace echo::codecs
