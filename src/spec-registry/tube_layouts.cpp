// KT: CActorLODCR and CSharedCanvasUICR, the two tables the arena_tubes members own that had no
// layout. Field names and offsets are the CS serializers' (ActorLOD, SharedCanvasUI,
// its actor pair "nodeid" + "type"); every stock file
// of each type decodes to EOF and re-authors byte-exact (kt_layouts_tests).
// WAYPOINT: CR15NetAIWaypointCR, owned by the ten named tube exits and the arena's grab points. Its
// inspector (registered under R15NetAIWaypoint, 96-byte stride) reads the
// flag word +0x20 (IsGrabPoint 0x1) and `tags`, a CTable of CSymbol64 at +0x28 (waypoint_tests).

#include "flat_table.hpp"

namespace echo::registry::detail {
namespace {

using VK = ValueKind;

#define ECHO_KT_BASE_FIELDS                                           \
    {kFieldInstanceName, "name",            VK::Sym, 0x00, 8},        \
    {kFieldActorNodeId,  "actornodeid",     VK::Sym, 0x08, 8},        \
    {FieldId{16},        "actorid",         VK::U32, 0x10, 2},        \
    {FieldId{17},        "numpooled",       VK::U32, 0x12, 2},        \
    {FieldId{18},        "lookup_flags",    VK::U32, 0x14, 4},        \
    {FieldId{19},        "component_flags", VK::U32, 0x18, 4},        \
    {FieldId{20},        "props_pad28",     VK::U32, 0x1C, 4}

// lowrange/highrange index the engine's LOD distance table; 6 selects the custom distance
// (CActorLODCS init).
constexpr FieldSpec kActorLodFields[] = {
    ECHO_KT_BASE_FIELDS,
    {FieldId{21}, "lowrange",       VK::U32, 0x20, 4},
    {FieldId{22}, "highrange",      VK::U32, 0x24, 4},
    {FieldId{23}, "customlowdist",  VK::F32, 0x28, 4},
    {FieldId{24}, "customhighdist", VK::F32, 0x2C, 4},
};

// canvasuiactor is a same-level actor nodeid (the CanvasUI host) and canvasui names that actor's
// CanvasUI component (CSharedCanvasUICS init).
constexpr FieldSpec kSharedCanvasUiFields[] = {
    ECHO_KT_BASE_FIELDS,
    {FieldId{21}, "model",                VK::Sym, 0x20, 8},
    {FieldId{22}, "texture",              VK::Sym, 0x28, 8},
    {FieldId{23}, "canvasuiactor.nodeid", VK::Sym, 0x30, 8},
    {FieldId{24}, "canvasuiactor.type",   VK::U32, 0x38, 4},
    {FieldId{25}, "canvasuiactor.pad12",  VK::U32, 0x3C, 4},
    {FieldId{26}, "canvasui",             VK::Sym, 0x40, 8},
};

constexpr FieldSpec kAiWaypointFields[] = {
    ECHO_KT_BASE_FIELDS,
    {FieldId{21}, "waypointflags", VK::U32, 0x20, 4},
    {FieldId{22}, "props_pad36",   VK::U32, 0x24, 4},
};

constexpr FieldSpec kSymbolFields[] = {
    {FieldId{16}, "value", VK::Sym, 0, 8},
};

#undef ECHO_KT_BASE_FIELDS

constexpr ElementSpec kActorLodRecord{"SActorLODCD::SProperties", 48, 8, kActorLodFields, {}, {}};
constexpr ElementSpec kSharedCanvasUiRecord{"SSharedCanvasUICD::SProperties", 72, 8, kSharedCanvasUiFields, {}, {}};
constexpr ElementSpec kChildElements[] = {
    {"CSymbol64", 8, 8, kSymbolFields, {}, {}},
};
constexpr ChildTableSpec kAiWaypointChildren[] = {{"tags", 0x28, 0}};
constexpr ElementSpec kAiWaypointRecord{"SR15NetAIWaypointCD::SProperties", 96, 8, kAiWaypointFields, kAiWaypointChildren, {}};

constexpr FlatTable kTables[] = {
    {"CActorLODCRWin10", "CComponentResource<NRadEngine::SActorLODCD,0> = CTableXT<SProperties>", &kActorLodRecord},
    {"CSharedCanvasUICRWin10", "CComponentResource<NRadEngine::SSharedCanvasUICD,0> = CTableXT<SProperties>",
     &kSharedCanvasUiRecord},
    {"CR15NetAIWaypointCRWin10", "CComponentResource<NRadGame::SR15NetAIWaypointCD,0> = CTableXT<SProperties>",
     &kAiWaypointRecord},
};

}  // namespace

FlatTableGroup tube_table_group() noexcept { return {kTables, kChildElements}; }

}  // namespace echo::registry::detail
