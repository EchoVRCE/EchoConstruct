#pragma once
// F16 P0: the open level's carried CR15NetCustomizationCR and CR15HeraldryCR rows, decoded for a read-only
// Inspector section. No ImGui: the Inspector draws these lines as text and the tests read them.
#include <echo/codecs/cosmetic_displays.hpp>
#include <echo/codecs/reward_items.hpp>
#include <echo/document-model/carried.hpp>
#include <echo/persistence/project.hpp>
#include <ui/preflight.hpp>

#include <filesystem>
#include <span>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace echo::ui {

class NameTable;
class EditorController;
struct CosmeticCatalog;

struct CosmeticDisplays {
    std::vector<codecs::CustomizationRow> customization;
    std::vector<codecs::HeraldryRow>      heraldry;
    std::vector<std::string>              unread;   // "<locator>: <why>" for a carried file that did not decode
};

CosmeticDisplays read_cosmetic_displays(const model::CarriedSet&, const std::filesystem::path& corpus);

struct CosmeticDisplayLine {
    std::string section;   // "Cosmetic display" or "Heraldry"
    std::string label;
    std::string value;
};

// The name a key is shown by: display_symbol with the open document, so the map's own keys read by name too.
using SymbolNamer = std::function<std::string(u64)>;

// Every decoded field of the rows `nodeid` owns, in layout order; empty when it owns none.
std::vector<CosmeticDisplayLine> cosmetic_display_lines(const CosmeticDisplays&, u64 nodeid, const SymbolNamer&);

// F16 P1, FW-COSMETICS 3.6: a display's slot defaults are picked from the game's reward items of the slot's family:
// the name table's "rwd_<first word of the slot kind>_" names, never free text, so every slot whose stock values come
// from a catalog family gets a picker ("tint_alignment_a" picks rwd_tint_ items). Empty for a kind with no family.
std::string slot_item_prefix(std::string_view slot_kind_name);
std::vector<u64> slot_item_choices(const NameTable&, u64 slot_kind);

// The slot defaults picked for `actor` (its actor-extras row's codecs::cosmetic_slots_field); empty when none.
std::vector<codecs::SlotDefaultEdit> slot_edits_of(const model::Actor&);

// `edits` with `slot` showing `item`: the slot's earlier pick is replaced, and dropped when `item` is the stock
// default, so a display set back to stock carries no pick.
std::vector<codecs::SlotDefaultEdit> with_slot_pick(std::vector<codecs::SlotDefaultEdit> edits, u64 slot, u64 item,
                                                    u64 stock_default);

// The rows `nodeid` owns with its picks applied: what the export ships for that display.
CosmeticDisplays displays_with_picks(const CosmeticDisplays&, u64 nodeid, std::span<const codecs::SlotDefaultEdit> picks,
                                     std::span<const codecs::CustomizationEdit> fields = {});

// The undoable edit (one step) that shows `item` in `actor`'s slot of kind `slot`. Refuses an actor that owns no
// display row or that slot kind, an actor with no actor-table row, and an item the slot's picker does not offer.
Result<persist::AuthoredCommand> author_display_slot(const model::Actor&, const CosmeticDisplays&, const NameTable&,
                                                     u64 slot, u64 item, const model::Document* doc = nullptr,
                                                     const CosmeticCatalog* catalog = nullptr);
// author_display_slot on the open level, submitted to the undo stack: the Inspector picker, the Cosmetics panel and
// MCP display.set_slot.
Status set_display_slot(EditorController&, ActorId, u64 slot, u64 item);

// F16 CUST: the customization fields changed on `actor` (its actor-extras row's codecs::customization_edits_field).
std::vector<codecs::CustomizationEdit> customization_edits_of(const model::Actor&);
// What a model field of `owner`'s row may name: none, then the instance names of the owner's model components, then
// the stock value when it is none of those.
std::vector<u64> customization_model_choices(const model::Actor& owner, u64 stock);
// The editable field of that engine name ("chassismodel", "priority"...); nullopt for every other name, the row
// head, the slot table ("defaults") and the body and equipment words included: those stay read only.
std::optional<codecs::CustomizationField> customization_field_named(std::string_view name) noexcept;
// The undoable edit (one step) that sets `field` of `actor`'s customization row to `bits` (a model symbol, or
// codecs::priority_bits / load_time_bits). Refuses an actor with no customization row or no actor-table row, a model
// the picker does not offer, and a priority or load time out of range. Setting a field back to stock drops its edit.
Result<persist::AuthoredCommand> author_customization_field(const model::Actor&, const CosmeticDisplays& stock,
                                                            codecs::CustomizationField, u64 bits);
// author_customization_field on the open level, submitted to the undo stack: the Inspector widgets, MCP
// display.set_customization and the registry's customization entities.
Status set_customization_field(EditorController&, ActorId, codecs::CustomizationField, u64 bits);

// Must-fail lever for cosmetic_display_tests: the lines leave out the slot rows. Production never sets it.
void set_cosmetic_lines_drop_slots_for_test(bool) noexcept;


inline constexpr std::string_view kRewardItemType = "CR15NetRewardItemCRWin10";
struct CatalogItem {
    u64         id{};
    std::string name;     // the row's id text (rwd_decal_...), its real name
    std::string family;   // "decal", "pattern"...: the id text's second word
    std::string display;  // the row's display name
};
// The game's cosmetics catalog: r14_glb_global_root's reward item table in the corpus, read once per corpus.
struct CosmeticCatalog {
    std::filesystem::path    corpus;
    codecs::RewardItemFile   file;
    std::vector<CatalogItem> items;      // file.items order
    std::vector<std::string> families;   // sorted, unique
    std::string              unread;     // why it did not load, in user words; empty when it did
    std::unordered_map<u64, std::size_t> index;   // item id -> its position in items and file.items
    const codecs::RewardItem* row(u64 id) const noexcept;
    const CatalogItem*        item(u64 id) const noexcept;
};
CosmeticCatalog        read_cosmetic_catalog(const std::filesystem::path& corpus);
const CosmeticCatalog& cosmetic_catalog(const std::filesystem::path& corpus);   // any thread; cached per corpus
// Indices into catalog.items of the family (empty: every family) whose name or display name holds `search`, any case.
std::vector<std::size_t> filter_catalog(const CosmeticCatalog&, std::string_view family, std::string_view search);

// "Make a copy" (gate cosmetics.copy). A copy is an Opaque resource named keys::map_scoped(map, "fw_cosmetics/<n>")
// holding one reward row, which the carried stage ships in the map's reward item table. What a copy holds: the stock
// row's references and numbers (every texture, material and type it names is a game id the game loads from its own
// install), the new id, and the user's own display name. The stock description, title words and reward lists are
// not copied, so no game text or game bytes ride along.
struct RewardCopy {
    ResourceId         id{};
    u64                key{};    // the resource's name hash, the row's id
    codecs::RewardItem row;
    std::string        name;     // the row's id text
    std::string        display;  // the user's display name
    codecs::CrTableState rows_table;
};
// Shown wherever a copy is made. In the stock files only r14_glb_global_root holds a reward item table, no level does.
inline constexpr std::string_view kCopyMayNotShow =
    "The game keeps every cosmetic in its shared data and none in a level, so it may ignore this copy. Not tested in game yet.";
std::optional<RewardCopy> reward_copy_of(const model::Resource&);
std::vector<RewardCopy>   reward_copies(const model::Document&);
// The game's rows are read only; only the map's own copies take edits.
bool reward_item_writable(const model::Document&, u64 item);
// One undo step: the copy and its cosmetics.copy Resource record. Refuses with the gate's why when cosmetics.copy is
// not offered, COS.COPY.UNKNOWN for an item the catalog does not hold, COS.COPY.NAME_LONG when the map name leaves no
// room in the 64-letter id, COS.COPY.NAME_EMPTY for an empty display name and COS.COPY.DISPLAY_LONG for one longer than
// the game's 63 letters.
Result<persist::AuthoredCommand> author_reward_copy(const model::Document&, std::string_view map_name, const CosmeticCatalog&,
                                                    u64 stock_item, std::string_view display_name);
// "remove copy", the cosmetics.copy ResourceRemover (2.7 rule 3, K3): one step that removes the copy, every display
// pick that shows it, and its record. COS.COPY.NONE for a key that is no copy.
Result<persist::AuthoredCommand> author_remove_reward_copy(const model::Document&, u64 key);
// A copy's display name ("displayname") as one undo step; COS.COPY.STOCK for the game's own items, and the two
// display-name refusals above.
Result<persist::AuthoredCommand> author_reward_copy_display(const model::Document&, u64 key, std::string_view display_name);
// The three above on the open level, submitted to the undo stack: the Cosmetics panel, reward_copy and the agent ops.
Result<u64> make_reward_copy(EditorController&, u64 stock_item, std::string display_name = {});
Status      remove_reward_copy(EditorController&, u64 key);
Status      set_reward_copy_display(EditorController&, u64 key, std::string_view display_name);
// The default display name of a copy: "<display name> (copy)", or the item's real name when it has none.
std::string default_copy_display(const CatalogItem&);
// The family of the catalog's items of reward type `type`; empty when the catalog holds none.
std::string family_of_type(const CosmeticCatalog&, u64 type);
// The name an item is shown by: display_symbol with `doc`, which names a copy "<display name> (<copy name>)".
std::string item_label(const NameTable&, const model::Document*, u64 item);
// FWR-67: ASM.COSMETIC.NO_OWNER in Problems before export: the map has copies and no object for them to belong to
// (the carried stage owns them by one of the objects the map ships). nullopt when it has no copy or has an object.
std::optional<PreflightFinding> cosmetics_no_owner_finding(const model::Document&);
// slot_item_choices plus the map's own copies of the slot's family (a copy keeps its stock row's type).
std::vector<u64> slot_item_choices(const NameTable&, u64 slot_kind, const model::Document&, const CosmeticCatalog&);
// A display slot as display.set_slot lists it: what it shows and what its picker offers, by the Inspector's names.
struct SlotListing {
    std::string              shows;
    std::vector<u64>         choices;
    std::vector<std::string> labels;   // choices order
};
SlotListing slot_listing(const NameTable&, const model::Document&, const CosmeticCatalog&, const codecs::CosmeticSlot&);

}  // namespace echo::ui
