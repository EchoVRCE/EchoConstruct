// K1b-c: CComponentLODCR. Each row's LOD entries are a nested CTable at +0x28 (120 B each), and
// each entry holds its own nested CTable at +0x40 (16 B each, populated only on two stock levels):
// the second level cr_ownership's carried shape measured. Every stock file tiles to EOF with both.
// `component` and `componenttype` are proven by value (componenttype holds component-system
// friendly-name hashes, CanvasUI's 0x35EC9A0128EC916F among them); other names are [OPEN].

#include "flat_table.hpp"

namespace echo::registry::detail {
namespace {

using VK = ValueKind;

#define ECHO_K1B_BASE_FIELDS                                          \
    {kFieldInstanceName, "name",            VK::Sym, 0x00, 8},        \
    {kFieldActorNodeId,  "actornodeid",     VK::Sym, 0x08, 8},        \
    {FieldId{16},        "actorid",         VK::U32, 0x10, 2},        \
    {FieldId{17},        "numpooled",       VK::U32, 0x12, 2},        \
    {FieldId{18},        "lookup_flags",    VK::U32, 0x14, 4},        \
    {FieldId{19},        "component_flags", VK::U32, 0x18, 4},        \
    {FieldId{20},        "props_pad28",     VK::U32, 0x1C, 4}

constexpr FieldSpec kComponentLodFields[] = {
    ECHO_K1B_BASE_FIELDS,
    {FieldId{21}, "lodset", VK::Sym, 0x0020, 8},
};

constexpr FieldSpec kLodRowFields[] = {
    {FieldId{16}, "name",          VK::Sym, 0x0000, 8},
    {FieldId{17}, "u64_08",        VK::U64, 0x0008, 8},
    {FieldId{18}, "component",     VK::Sym, 0x0010, 8},
    {FieldId{19}, "componenttype", VK::Sym, 0x0018, 8},
    {FieldId{20}, "sym20",         VK::Sym, 0x0020, 8},
    {FieldId{21}, "u32_28",        VK::U32, 0x0028, 4},
    {FieldId{22}, "u32_2c",        VK::U32, 0x002c, 4},
    {FieldId{23}, "f30",           VK::F32, 0x0030, 4},
    {FieldId{24}, "f34",           VK::F32, 0x0034, 4},
    {FieldId{25}, "u32_38",        VK::U32, 0x0038, 4},
    {FieldId{26}, "u32_3c",        VK::U32, 0x003c, 4},
};

constexpr FieldSpec kLodRowEntryFields[] = {
    {FieldId{16}, "sym00",  VK::Sym, 0x0000, 8},
    {FieldId{17}, "u32_08", VK::U32, 0x0008, 4},
    {FieldId{18}, "u32_0c", VK::U32, 0x000c, 4},
};

#undef ECHO_K1B_BASE_FIELDS

constexpr ChildTableSpec kLodRowChildren[] = {{"entries", 0x40, 1}};
constexpr ElementSpec    kChildElements[] = {
    {"SComponentLODCD::SLOD", 120, 8, kLodRowFields, kLodRowChildren, {}},
    {"SComponentLODCD::SLODEntry", 16, 8, kLodRowEntryFields, {}, {}},
};
constexpr ChildTableSpec kComponentLodChildren[] = {{"lods", 0x28, 0}};
constexpr ElementSpec    kComponentLodRecord{"SComponentLODCD::SProperties", 96, 8, kComponentLodFields,
                                          kComponentLodChildren, {}};

constexpr FlatTable kTables[] = {
    {"CComponentLODCRWin10", "CComponentResource<NRadEngine::SComponentLODCD,0> = CTableXT<SProperties>",
     &kComponentLodRecord},
};

}  // namespace

FlatTableGroup component_lod_table_group() noexcept { return {kTables, kChildElements}; }

}  // namespace echo::registry::detail
