// K1b-c: CR15NetBalanceSettingsCR. Each row is the 32 B component header plus a nested CTable at +0x20
// of CSymbol64 names: the CJsonResource files the level's rules scripts read. Every stock file tiles
// to EOF with it. Each row's owner is an actor of the level's own actor table (FS_K1BC2.md).

#include "flat_table.hpp"

namespace echo::registry::detail {
namespace {

using VK = ValueKind;

constexpr FieldSpec kBalanceSettingsFields[] = {
    {kFieldInstanceName, "name",            VK::Sym, 0x00, 8},
    {kFieldActorNodeId,  "actornodeid",     VK::Sym, 0x08, 8},
    {FieldId{16},        "actorid",         VK::U32, 0x10, 2},
    {FieldId{17},        "numpooled",       VK::U32, 0x12, 2},
    {FieldId{18},        "lookup_flags",    VK::U32, 0x14, 4},
    {FieldId{19},        "component_flags", VK::U32, 0x18, 4},
    {FieldId{20},        "props_pad28",     VK::U32, 0x1C, 4},
};

constexpr FieldSpec kSettingsNameFields[] = {
    {FieldId{16}, "name", VK::Sym, 0x00, 8},
};

constexpr ElementSpec    kChildElements[] = {{"CSymbol64", 8, 8, kSettingsNameFields, {}, {}}};
constexpr ChildTableSpec kBalanceSettingsChildren[] = {{"names", 0x20, 0}};
constexpr ElementSpec    kBalanceSettingsRecord{"SR15NetBalanceSettingsCD::SProperties", 88, 8, kBalanceSettingsFields,
                                             kBalanceSettingsChildren, {}};

constexpr FlatTable kTables[] = {
    {"CR15NetBalanceSettingsCRWin10", "CComponentResource<SR15NetBalanceSettingsCD,0> = CTableXT<SProperties>",
     &kBalanceSettingsRecord},
};

}  // namespace

FlatTableGroup balance_settings_table_group() noexcept { return {kTables, kChildElements}; }

}  // namespace echo::registry::detail
