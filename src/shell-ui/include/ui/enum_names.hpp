#pragma once
// Names for a number a script pin or an Inspector field holds ("mode 2" reads "Position"), from
// data/ui/enum_names.tsv. Every row names its source; a value no source names is never given a name.
#include <echo/foundation/primitives.hpp>
#include <echo_contracts.hpp>

#include <cstddef>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace echo::ui {

class NameTable;
struct ObjectRef;

struct EnumValue {
    i64         value = 0;
    std::string label;
    bool        named = true;   // false: a value stock levels use that no source names; `label` is the number
};

// A row whose label is kUnnamedRowLabel lists a value stock levels use that no source names (tools/enum_value_scan.py).
// It keeps the value out of "not a stock value" and draws as the number, with kNoNameKnown as its tooltip.
inline constexpr std::string_view kUnnamedRowLabel = "-";
inline constexpr std::string_view kNoNameKnown     = "(no name known)";

class EnumNames {
public:
    // Rows "class<TAB>field<TAB>value<TAB>label<TAB>source" after a header row; '#' starts a comment. Refuses a row
    // without a label or a source, a value that is not a whole number, and a (class, field, value) given twice.
    static std::optional<EnumNames> parse(std::string_view text, std::string& refusal);
    // The named values of one node type's pin or one component's field, in table order; empty when none are named.
    std::span<const EnumValue> values(std::string_view cls, std::string_view field) const;
    std::size_t                rows() const noexcept { return rows_; }

private:
    std::unordered_map<u64, std::vector<EnumValue>> by_key_;
    std::size_t                                     rows_ = 0;
};

// data/ui/enum_names.tsv beside the executable, read once; empty (every number stays a number) when it is missing.
const EnumNames& enum_names();
// enum_names_tests' must-fail lever: every lookup answers no names.
void set_enum_names_raw(bool raw) noexcept;

// The rows of a name table that name a component's value without evidence, one "line N: Class.field V 'Label': why"
// each. A component (a registry CR type without "Win10") may be named only by an engine citation ("echovr.exe sub_<hex>",
// "libr15.dll 0x<hex>") or by the scan's join with the game's own enums; a kUnnamedRowLabel row cites
// "stock levels: N". Node-pin rows are not checked here.
std::vector<std::string> guessed_component_names(std::string_view tsv);

// The named values of a component's field, the table's class being the component's registry type without its
// "Win10" suffix ("CEventCR"), so two types sharing a field name never share names. Defined beside the Inspector's
// registry (inspect_registry.cpp).
std::span<const EnumValue> component_field_names(const EnumNames& table, CsNameHash system, std::string_view field);

// What a field shows for the number it holds; none of these labels ever reads "#<number>".
// The value's name, else the number marked "7 (not a stock value)": shown, kept and still editable.
std::string enum_value_label(std::span<const EnumValue> names, i64 value);
inline constexpr std::string_view kUnnamedValueLabel = "Unnamed value (raw id under Advanced)";
// A symbol, event or resource reference: its recovered name, the sound event's label (`sound`), else
// kUnnamedValueLabel. `names` nullptr: no level is open.
std::string symbol_value_label(const NameTable* names, u64 value, u64 none, bool sound);
// An object reference by nodeid: "None" for 0, the object's reference label (`found`, object_ref.hpp), else
// "Missing object".
std::string object_value_label(u64 nodeid, const ObjectRef* found);
// enum_names_tests' must-fail lever for inspect.no_raw_ids: an object reads "Object #<index>", as the old pickers did.
void set_names_raw_id(bool raw) noexcept;

// A drop-down of the named values plus "Other" for a typed number; a value outside the table shows as
// enum_value_label does and is kept. Returns the chosen value on the frame it is chosen. Drawn by
// app/inspect_draw.cpp; `mixed`: the selected objects hold different values.
std::optional<i64> enum_combo(std::span<const EnumValue> names, i64 current, bool mixed = false);

}  // namespace echo::ui
