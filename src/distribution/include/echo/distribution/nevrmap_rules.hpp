#pragma once
// The one rule for what a CDN package may carry of a game file (CDN_DESIGN 5.4, AUDIT4 D1, the ruling on capped
// duplicates), and the delta recipes that carry a stock-derived asset instead of its bytes. E1, E2 and E4 all
// decide through classify_shipped; nevr's PC4 parser and PC10 rebuild read the same recipes.
#include <cstddef>
#include <functional>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

#include <echo/distribution/nevrmap_format.hpp>
#include <echo/foundation/primitives.hpp>

namespace echo::nevrmap {

inline constexpr std::string_view kFindingRekeySite = "NEVRMAP.REKEY_SITE";
inline constexpr std::string_view kFindingRecipeVerify = "NEVRMAP.RECIPE_VERIFY";   // a built recipe did not rebuild its row

// `to`, little-endian, written over `width` bytes at `at`. Recipe format 2 has no `from` (CODE_AUDIT_EC1 B1): it
// would carry the stock bytes, and the stock source's sha256 already pins what an edit replaces.
struct FieldEdit {
    std::size_t at{};
    u8          width{};   // 1, 2, 4 or 8
    u64         to{};
    bool operator==(const FieldEdit&) const = default;
};

// copy: [offset, offset + size) of the stock bytes; insert: the same range of Recipe::inserts.
struct DiffOp {
    bool        insert{};
    std::size_t offset{}, size{};
    bool operator==(const DiffOp&) const = default;
};

enum class EditKind : u8 { Fields, Diff };

struct Recipe {
    EditKind               kind{};
    std::vector<FieldEdit> fields;
    std::vector<DiffOp>    diff;
    std::vector<u8>        inserts;   // the writer appends these to the recipe member and rebases the insert offsets
};

// min(result_size / kRecipeInsertDivisor, kRecipeInsertMax): the authored bytes one recipe may carry.
std::size_t recipe_insert_cap(std::size_t result_size) noexcept;
// Every byte a recipe carries is authored: a field's width counts like an insert's size.
std::size_t recipe_insert_bytes(const Recipe&) noexcept;
// Those bytes in order (each field's `to`, or the inserts), for the stock block check.
std::vector<u8> recipe_payload(const Recipe&);

// The recipe that rebuilds `result` from `stock`: fields when the size is unchanged and at most kRecipeOpsMax ops
// cover the change (one per changed aligned 8-byte word, narrowed to the aligned 1, 2 or 4 bytes that hold all
// of its changes, so `to` carries as few unchanged stock bytes as it can), else a diff (a greedy match against the stock's 32-byte windows at 16-byte-aligned offsets,
// extended both ways). Pure, so a re-export is byte-stable. nullopt when it would exceed recipe_insert_cap,
// kRecipeOpsMax or kRecipeResultMax.
std::optional<Recipe> build_recipe(std::span<const u8> stock, std::span<const u8> result);
// What PC10 rebuilds: nullopt when an op leaves its bounds or overlaps the one before it.
std::optional<std::vector<u8>> apply_recipe(std::span<const u8> stock, const Recipe&);
std::optional<std::vector<u8>> apply_field_edits(std::span<const u8> stock, std::span<const FieldEdit>);

// E0's find_stock_block: the stock resource a whole aligned 4 KiB stock block found in the bytes belongs to.
using StockBlockFinder = std::function<std::optional<u64>(std::span<const u8>)>;

enum class ShipRoute : u8 { Authored, Recipe, Refused };
struct ShipDecision {
    ShipRoute             route{};
    std::string_view      code;             // Refused: kFindingStockBlocks, kFindingRecipeCap or kFindingRecipeVerify
    std::optional<u64>    stock_block_of;   // Refused: the stock resource still inside
    std::optional<Recipe> recipe;           // Recipe
    bool                  over_cap{};       // a derived row no recipe within the caps could carry
    bool                  keeps_structure{};   // Refused RECIPE_CAP with no stock block: keeps_stock_structure
};

// The ruling on capped duplicates (3.1-R2 as amended by CODE_AUDIT_EC1 M1): a duplicate too changed for a recipe
// ships as the map's own file only once it is re-authored, measured against its stock source. It keeps the stock's
// structure when more than 1 in kStructureSameOffsetDivisor of its bytes equal the stock's at the same offset, or
// when it shares a run of kStructureRunBytes or more with the stock anywhere. A run of period 8 or less (padding, a
// solid colour) carries at most 8 bytes of the game's and is not counted, as E0's block index skips such blocks.
inline constexpr std::size_t kStructureRunBytes = 64;
inline constexpr std::size_t kStructureSameOffsetDivisor = 100;
bool keeps_stock_structure(std::span<const u8> stock, std::span<const u8> result);
// `stock` is a derived row's stock source, nullopt for a row of the map's own. Under kStockBytesMinSize a row ships
// as authored. A derived row is a recipe when one fits recipe_insert_cap and what is left of
// kRecipeMapInsertMax (`map_insert_used`, which the recipe then adds to) and carries no stock block; a recipe
// carrying one is refused STOCK_BLOCKS. A row over the caps, or of the map's own, ships as authored only when no
// stock block is in it, else it is refused (RECIPE_CAP for a derived row, STOCK_BLOCKS otherwise). A derived row over
// the caps is also refused RECIPE_CAP (keeps_structure) while it keeps its stock source's structure.
ShipDecision classify_shipped(std::span<const u8> bytes, std::optional<std::span<const u8>> stock, const StockBlockFinder&,
                              std::size_t& map_insert_used);
std::string_view ship_route_name(ShipRoute) noexcept;

// The PNG container: the signature, IHDR first, chunks that tile the file, IEND last. Pixels are not decoded.
bool is_png_container(std::span<const u8>);

// The edits script_rekey made to a stock script: every changed byte must lie in the imm64 of a `mov r64, imm64`
// (REX.W 0x48 or 0x49, then 0xB8-0xBF) inside an executable section of the stock PE, the sites must not overlap
// (the 2-byte opcode included), and each new value must be one of `allowed_to` (sorted: the map's level and the
// names of its own records). Exactly what nevr's rekey_site check accepts. Refused kFindingRekeySite otherwise.
Result<std::vector<FieldEdit>> rekey_edits(std::span<const u8> stock_dll, std::span<const u8> rekeyed_dll, std::span<const u64> allowed_to,
                                           std::string_view subject);

}  // namespace echo::nevrmap
