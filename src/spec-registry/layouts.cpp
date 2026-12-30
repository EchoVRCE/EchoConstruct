// The per-type layout table. This file is DATA: adding a type is a row here, never a new codec.
//
// Every layout below is byte-verified against the stock corpus by tests/roundtrip_main.cpp. The
// evidence for each element is cited in the comment above it; a layout with no citation does not
// belong in this file, because a layout that is not LOCKED makes its type a TRACKED GAP (04 §4.2)
// and a tracked gap is a failure state, not an excuse state.

#include <echo/spec-registry/registry.hpp>

#include "layout_groups.hpp"
#include "physics_layouts.hpp"

#include <algorithm>
#include <deque>
#include <string>
#include <unordered_map>
#include <vector>

namespace echo::registry {
namespace {

using VK = ValueKind;

// SncaComponentData::SProperties — 32 B, align 8.
// component_flags bits: 0x01 DisableComponentOnInit, 0x02 EditorOnly, 0x04 PIECompliant,
// 0x08 NeedsActorData, 0x10 DetachOnParentDisable, 0x20 IgnorePhysicsOnDetach.
// props_pad28 has no located reader and is 0 in 28,056/28,056 stock rows (OPEN-6).
constexpr FieldSpec kBaseFields[] = {
    {kFieldInstanceName, "name",            VK::Sym, 0,  8},
    {kFieldActorNodeId,  "actornodeid",     VK::Sym, 8,  8},
    {FieldId{16},        "actorid",         VK::U32, 16, 2},
    {FieldId{17},        "numpooled",       VK::U32, 18, 2},
    {FieldId{18},        "lookup_flags",    VK::U32, 20, 4},
    {FieldId{19},        "component_flags", VK::U32, 24, 4},
    {FieldId{20},        "props_pad28",     VK::U32, 28, 4},
};

// STransformCD::SProperties — 176 B, align 8
// [STransformCD::SProperties::Inspect<CJsonInspectorRead>].
// `staticactor` (+0x54) is the render gate: CTransformCS::InitTransformCI does
// `*(BYTE*)(a2+3) = (*(DWORD*)(a3+84) == 0)`, so a static world actor with staticactor == 0 never
// gets a composed static world matrix and its geometry collapses.
// `pad48` (+0x48) is alignment fill that Inspect does not reflect; it is 0 in 2,087/2,087 rows but
// is carried as a field because a byte we do not model is a byte we cannot re-author.
constexpr FieldSpec kTransformFields[] = {
    {kFieldInstanceName, "name",                VK::Sym,  0x00,  8},
    {kFieldActorNodeId,  "actornodeid",         VK::Sym,  0x08,  8},
    {FieldId{16},        "actorid",             VK::U32,  0x10,  2},
    {FieldId{17},        "numpooled",           VK::U32,  0x12,  2},
    {FieldId{18},        "lookup_flags",        VK::U32,  0x14,  4},
    {FieldId{19},        "component_flags",     VK::U32,  0x18,  4},
    {FieldId{20},        "props_pad28",         VK::U32,  0x1C,  4},
    {FieldId{21},        "init_rotation",       VK::Quat, 0x20, 16},
    {FieldId{22},        "init_position",       VK::Vec3, 0x30, 12},
    {FieldId{23},        "init_scale",          VK::Vec3, 0x3C, 12},
    {FieldId{24},        "pad48",               VK::U64,  0x48,  8},
    {FieldId{25},        "parenttype",          VK::U32,  0x50,  4},
    {FieldId{26},        "staticactor",         VK::U32,  0x54,  4},
    {FieldId{27},        "parentxf_nodeid",     VK::Sym,  0x58,  8},
    {FieldId{28},        "parentxf_type",       VK::U32,  0x60,  4},
    {FieldId{29},        "parentxf_pad",        VK::U32,  0x64,  4},
    {FieldId{30},        "parentxf_component",  VK::Sym,  0x68,  8},
    {FieldId{31},        "model_nodeid",        VK::Sym,  0x70,  8},
    {FieldId{32},        "model_type",          VK::U32,  0x78,  4},
    {FieldId{33},        "model_pad",           VK::U32,  0x7C,  4},
    {FieldId{34},        "model_component",     VK::Sym,  0x80,  8},
    {FieldId{35},        "jointorrefpointname", VK::Sym,  0x88,  8},
    {FieldId{36},        "offset",              VK::Vec3, 0x90, 12},
    {FieldId{37},        "transformoffsettype", VK::U32,  0x9C,  4},
    {FieldId{38},        "rotation",            VK::Quat, 0xA0, 16},
};

// ── The GEOMETRY-BEARING types ──────────────────────────────────────────────────────────────────
//
// Derived in `recon/geometry_layouts/` (GEOMETRY_LAYOUTS.md), from the engine's own serialise and
// inspect functions — never from a symbol name and never fitted to the bytes. The corpus is the
// ORACLE: 110 / 110 files and 2,404,712 / 2,404,712 bytes round-trip byte-exact, 29,331 records.
//
//   CStaticInstanceModelCRWin10   9,201 records   level geometry placement (the walls)
//   CLevelAABBCRWin10             9,201 records   per-instance world AABB
//   CBoundingSphereCRWin10        6,388 records   per-actor bounding sphere
//   CTextureStreamingCRWin10      4,541 records   per-actor streamed texture set
//
// The first shares SBaseInstanceModelCD::SResource with the already-LOCKED CInstanceModelCRWin10,
// and every slot ROLE and record offset below matches that table independently — which is the
// corroboration that the roles are the engine's and not this campaign's reading of them.

// The leaf element types the SBaseInstanceModelCD::SResource split streams. Their alignment floors
// are the `if (align <= N) align = N` in each InspectTable<CTable<T>>, read out of the binary:
//   CTable<unsigned short>  floor 2
//   CTable<CColor4f>        floor 4
//   CTable<SHLODParent>     floor 8, stride 16
// ★ The u16 and CColor4f floors are CORPUS-VACUOUS on these four types (recon/geometry_layouts/
//   geom_floor_report.json: forcing either to 1 moves 0 / 110 files) — recorded, not hidden.
constexpr FieldSpec kLookupFields[] = {
    {FieldId{16}, "name",         VK::Sym, 0,  8},
    {FieldId{17}, "actornodeid",  VK::Sym, 8,  8},
    {FieldId{18}, "actorid",      VK::U32, 16, 2},
    {FieldId{19}, "numpooled",    VK::U32, 18, 2},
    {FieldId{20}, "lookup_flags", VK::U32, 20, 4},
};
constexpr FieldSpec kWordFields[]  = {{FieldId{16}, "value", VK::U64, 0, 8}};
constexpr FieldSpec kSymFields[]   = {{FieldId{16}, "value", VK::Sym, 0, 8}};
constexpr FieldSpec kU16Fields[]   = {{FieldId{16}, "value", VK::U32, 0, 2}};
constexpr FieldSpec kF32Fields[]   = {{FieldId{16}, "value", VK::F32, 0, 4}};
constexpr FieldSpec kColorFields[] = {
    {FieldId{16}, "r", VK::F32, 0,  4}, {FieldId{17}, "g", VK::F32, 4,  4},
    {FieldId{18}, "b", VK::F32, 8,  4}, {FieldId{19}, "a", VK::F32, 12, 4},
};
// SStaticInstanceModelCD::SHLODParent — 16 B, align 8. The corpus CANNOT show this: the table is
// empty in 25/25 files, so the size comes from the engine's own `16 * v2` allocation
// [InspectTable<CTable<SHLODParent>>].
constexpr FieldSpec kHlodFields[] = {
    {FieldId{16}, "actor", VK::Sym, 0, 8},
    {FieldId{17}, "name",  VK::Sym, 8, 8},
};

// SStaticInstanceModelCD::SProperties — 88 B, align 8. Its first 72 are
// SBaseInstanceModelCD::SProperties [Inspect<CJsonInspectorRead>];
// `hlodparent` is the derived class's own.
constexpr FieldSpec kSimPropsFields[] = {
    {FieldId{16}, "name",              VK::Sym, 0,  8}, {FieldId{17}, "actornodeid",  VK::Sym, 8,  8},
    {FieldId{18}, "actorid",           VK::U32, 16, 2}, {FieldId{19}, "numpooled",    VK::U32, 18, 2},
    {FieldId{20}, "lookup_flags",      VK::U32, 20, 4}, {FieldId{21}, "component_flags", VK::U32, 24, 4},
    {FieldId{22}, "props_pad28",       VK::U32, 28, 4}, {FieldId{23}, "asset",        VK::Sym, 32, 8},
    {FieldId{24}, "transformname",     VK::Sym, 40, 8}, {FieldId{25}, "r",            VK::F32, 48, 4},
    {FieldId{26}, "g",                 VK::F32, 52, 4}, {FieldId{27}, "b",            VK::F32, 56, 4},
    {FieldId{28}, "a",                 VK::F32, 60, 4}, {FieldId{29}, "LightMaskBitFlags", VK::U32, 64, 2},
    {FieldId{30}, "lodmask",           VK::U32, 66, 2}, {FieldId{31}, "loddistancescale", VK::F32, 68, 4},
    {FieldId{32}, "hlodparent.actor",  VK::Sym, 72, 8}, {FieldId{33}, "hlodparent.name", VK::Sym, 80, 8},
};

// THE RECORD IS VIRTUAL: the SProperties spine, then the two COLUMN tables that mirror no part of
// it. `assetindex` and `hlodparentindex` are the u16 positions SResource::Finalize writes for each
// component into the two deduplicated pools, so
// they are content in their own right and not a second copy of anything.
constexpr FieldSpec kSimRecordFields[] = {
    {kFieldInstanceName, "name",             VK::Sym, 0,  8},
    {kFieldActorNodeId,  "actornodeid",      VK::Sym, 8,  8},
    {FieldId{16}, "actorid",                 VK::U32, 16, 2},
    {FieldId{17}, "numpooled",               VK::U32, 18, 2},
    {FieldId{18}, "lookup_flags",            VK::U32, 20, 4},
    {FieldId{19}, "component_flags",         VK::U32, 24, 4},
    {FieldId{20}, "props_pad28",             VK::U32, 28, 4},
    {FieldId{21}, "asset",                   VK::Sym, 32, 8},
    {FieldId{22}, "transformname",           VK::Sym, 40, 8},
    {FieldId{23}, "r",                       VK::F32, 48, 4},
    {FieldId{24}, "g",                       VK::F32, 52, 4},
    {FieldId{25}, "b",                       VK::F32, 56, 4},
    {FieldId{26}, "a",                       VK::F32, 60, 4},
    {FieldId{27}, "LightMaskBitFlags",       VK::U32, 64, 2},
    {FieldId{28}, "lodmask",                 VK::U32, 66, 2},
    {FieldId{29}, "loddistancescale",        VK::F32, 68, 4},
    {FieldId{30}, "hlodparent.actor",        VK::Sym, 72, 8},
    {FieldId{31}, "hlodparent.name",         VK::Sym, 80, 8},
    {FieldId{32}, "assetindex",              VK::U32, 88, 2},
    {FieldId{33}, "hlodparentindex",         VK::U32, 90, 2},
};

// SLevelAABBCD::SProperties — 56 B, align 8. `box` is the world-space AABB the preview needs.
// [SLevelAABBCD::SProperties::Inspect<CJsonInspectorRead>]
constexpr FieldSpec kAabbFields[] = {
    {kFieldInstanceName, "name",        VK::Sym,  0,  8},
    {kFieldActorNodeId,  "actornodeid", VK::Sym,  8,  8},
    {FieldId{16}, "actorid",            VK::U32,  16, 2},
    {FieldId{17}, "numpooled",          VK::U32,  18, 2},
    {FieldId{18}, "lookup_flags",       VK::U32,  20, 4},
    {FieldId{19}, "component_flags",    VK::U32,  24, 4},
    {FieldId{20}, "props_pad28",        VK::U32,  28, 4},
    {FieldId{21}, "box.b",              VK::Vec3, 32, 12},
    {FieldId{22}, "box.t",              VK::Vec3, 44, 12},
};

// SBoundingSphereCD::SProperties — 48 B, align 8. CBoundingSphereCS::InitBoundingSphereCI reads
// +32..+44 as the CSphere centre and +44 as its radius; the four
// JSON names are from the importer.
constexpr FieldSpec kSphereFields[] = {
    {kFieldInstanceName, "name",        VK::Sym, 0,  8},
    {kFieldActorNodeId,  "actornodeid", VK::Sym, 8,  8},
    {FieldId{16}, "actorid",            VK::U32, 16, 2},
    {FieldId{17}, "numpooled",          VK::U32, 18, 2},
    {FieldId{18}, "lookup_flags",       VK::U32, 20, 4},
    {FieldId{19}, "component_flags",    VK::U32, 24, 4},
    {FieldId{20}, "props_pad28",        VK::U32, 28, 4},
    {FieldId{21}, "centerx",            VK::F32, 32, 4},
    {FieldId{22}, "centery",            VK::F32, 36, 4},
    {FieldId{23}, "centerz",            VK::F32, 40, 4},
    {FieldId{24}, "radius",             VK::F32, 44, 4},
};

// STextureStreamingCD::SProperties — 40 B, align 8. Size and floor are the engine's own
// `40 * v2` / `if (align <= 8)`; `assetname` is from the JSON
// importer.
constexpr FieldSpec kTexFields[] = {
    {kFieldInstanceName, "name",        VK::Sym, 0,  8},
    {kFieldActorNodeId,  "actornodeid", VK::Sym, 8,  8},
    {FieldId{16}, "actorid",            VK::U32, 16, 2},
    {FieldId{17}, "numpooled",          VK::U32, 18, 2},
    {FieldId{18}, "lookup_flags",       VK::U32, 20, 4},
    {FieldId{19}, "component_flags",    VK::U32, 24, 4},
    {FieldId{20}, "props_pad28",        VK::U32, 28, 4},
    {FieldId{21}, "assetname",          VK::Sym, 32, 8},
};

constexpr ElementSpec kBase{"SncaComponentData::SProperties", 32, 8, kBaseFields, {}, {}};
constexpr ElementSpec kTransform{"STransformCD::SProperties", 176, 8, kTransformFields, {}, {}};
constexpr ElementSpec kLookup{"SncaComponentData::SLookup", 24, 8, kLookupFields, {}, {}};
constexpr ElementSpec kWord{"unsigned long long", 8, 8, kWordFields, {}, {}};
constexpr ElementSpec kSym{"CSymbol64", 8, 8, kSymFields, {}, {}};
constexpr ElementSpec kU16{"unsigned short", 2, 2, kU16Fields, {}, {}};
constexpr ElementSpec kColor{"CColor4f", 16, 4, kColorFields, {}, {}};
constexpr ElementSpec kF32{"float", 4, 4, kF32Fields, {}, {}};
constexpr ElementSpec kHlod{"SStaticInstanceModelCD::SHLODParent", 16, 8, kHlodFields, {}, {}};
constexpr ElementSpec kSimProps{"SStaticInstanceModelCD::SProperties", 88, 8, kSimPropsFields, {}, {}};
constexpr ElementSpec kSimRecord{"CStaticInstanceModelCRWin10 record", 92, 8, kSimRecordFields, {}, {}};
constexpr ElementSpec kAabb{"SLevelAABBCD::SProperties", 56, 8, kAabbFields, {}, {}};
constexpr ElementSpec kSphere{"SBoundingSphereCD::SProperties", 48, 8, kSphereFields, {}, {}};
constexpr ElementSpec kTex{"STextureStreamingCD::SProperties", 40, 8, kTexFields, {}, {}};

// The elements the hand-written rows below stream. They are appended AFTER the generated element
// table, which is what keeps the indices that table embeds valid.
constexpr ElementSpec kHandWritten[] = {kBase, kTransform, kLookup, kWord,  kSym,  kU16,
                                        kColor, kF32,      kHlod,   kSimProps, kSimRecord,
                                        kAabb,  kSphere,   kTex};
constexpr u32 kBaseElement = 0;
constexpr u32 kTransformElement = 1;
constexpr u32 kLookupElement = 2;
constexpr u32 kWordElement = 3;
constexpr u32 kSymElement = 4;
constexpr u32 kU16Element = 5;
constexpr u32 kColorElement = 6;
constexpr u32 kF32Element = 7;
constexpr u32 kHlodElement = 8;
constexpr u32 kSimPropsElement = 9;
constexpr u32 kAabbElement = 11;
constexpr u32 kSphereElement = 12;
constexpr u32 kTexElement = 13;

// A flat CR file is one descriptor followed by count x entry, with no other header. That IS the
// whole shape of CComponentResource<XCD,(EComponentDataLayout)0>::Attach — Attach(56), one
// CTableXT<SProperties>, then the EOF assert.
constexpr SlotSpec kFlatBase[] = {{"properties", 0, SlotRole::Spine, kBaseElement, 0, 0, 0}};
constexpr SlotSpec kFlatTransform[] = {{"properties", 0, SlotRole::Spine, kTransformElement, 0, 0, 0}};
constexpr SlotSpec kFlatAabb[] = {{"properties", 0, SlotRole::Spine, kAabbElement, 0, 0, 0}};
constexpr SlotSpec kFlatSphere[] = {{"properties", 0, SlotRole::Spine, kSphereElement, 0, 0, 0}};
constexpr SlotSpec kFlatTex[] = {{"properties", 0, SlotRole::Spine, kTexElement, 0, 0, 0}};

// SncaComponentData::SCombined<SStaticInstanceModelCD>: a 680-byte header — twelve descriptors and
// the bitmap's u64 bit_count at +112 — then the payloads in header order, then EOF exactly.
// [CBinaryStreamInspectorAttach::Fixup<SCombined<SStaticInstanceModelCD>>
//  for Attach(680) and the last three tables; SBaseInstanceModelCD::SResource::Inspect
//  <CPointerFixupInspector> for the nine the base contributes, with their element types.]
//
// The ROLES are SBaseInstanceModelCD::SResource::Grow's own: it
// copies SProperties[0,24) to @0, +40 to @232, +48 to @288, +64 to @344, +66 to @400 and +68 to
// @456, so those six MIRROR the record; it appends SProperties.asset (+32) to @120, which
// ::Finalize then deduplicates into a sorted pool while rewriting @176 as each
// component's u16 index into it. @512 / @568 are the same pairing for `hlodparent`.
// Every one of those roles matches the already-LOCKED
// CInstanceModelCRWin10 row in cr_shapes.gen.cpp, which shares this base.
constexpr SlotSpec kStaticInstanceModelSlots[] = {
    {"lookup",            0,   SlotRole::Projection,  kLookupElement,   0,  0,   0},
    {"bitwords",          56,  SlotRole::Bitmap,      kWordElement,     0,  112, 0},
    {"modelassets",       120, SlotRole::Independent, kSymElement,      0,  0,   0},
    {"assetindices",      176, SlotRole::Column,      kU16Element,      88, 0,   0},
    {"transformnames",    232, SlotRole::Projection,  kSymElement,      40, 0,   0},
    {"instancecolors",    288, SlotRole::Projection,  kColorElement,    48, 0,   0},
    {"instanceflags1",    344, SlotRole::Projection,  kU16Element,      64, 0,   0},
    {"instanceflags2",    400, SlotRole::Projection,  kU16Element,      66, 0,   0},
    {"instancescales",    456, SlotRole::Projection,  kF32Element,      68, 0,   0},
    {"hlodparents",       512, SlotRole::Independent, kHlodElement,     0,  0,   0},
    {"hlodparentindices", 568, SlotRole::Column,      kU16Element,      90, 0,   0},
    {"properties",        624, SlotRole::Spine,       kSimPropsElement, 0,  0,   0},
};

// The 16 types whose record is exactly SncaComponentData::SProperties. Verified corpus-wide:
// 228 files / 28,056 rows conform to [56-byte descriptor][count x 32] with exact EOF closure,
// props_pad28 == 0 in 28,056/28,056, component_flags in {0,1,4,5,16,52} and lookup_flags in {0,1}.
constexpr std::string_view kBaseOnlyTypes[] = {
    "CActorRegionLODCRWin10",        "CDynamicLODRegionTargetCRWin10",
    "CFrustumCullCRWin10",           "CInputCRWin10",
    "CMaterialTypeCRWin10",          "COcclusionCullCRWin10",
    "CR15FrisbeeCRWin10",            "CR15NetActorCRWin10",
    "CR15NetHoloBitCRWin10",         "CR15NetIdCRWin10",
    "CR15NetVarCRWin10",             "CResourceLoaderCRWin10",
    "CSVOPathPlannerCRWin10",        "CStaticLODRegionTargetCRWin10",
    "CStaticRaycastCRWin10",         "CTextureOverrideCRWin10",
};

// A CR row: the type name, its header shape, its slots and its record. The SR- id is derived from
// the type name by one rule, so a row cannot be added with a spec id that names nothing.
struct CrRow {
    std::string_view          type_name;
    std::string_view          engine_struct;
    u32                       header_size;
    u32                       spine_slot;
    std::span<const SlotSpec> slots;
    const ElementSpec*        record;
};

// The static world mesh's roster id. A LITERAL, for the reason stated where it is appended.
constexpr std::string_view kMeshResourceSpec = "SR-FMT-CGINSTANCEDMODELRESOURCEWIN10";
// The texture pixels. A LITERAL for the same reason as the row above.
constexpr std::string_view kTextureResourceSpec = "SR-FMT-CGTEXTURERESOURCEWIN10";
// The two collision containers, for the same reason and by the same rule as the two rows above.
// ★ RUNG 4 NEEDS BOTH OF THEM AND THEY NEVER CALL EACH OTHER: CPhysics feeds the solver bodies,
//   CBVH feeds the Embree static raycast (live on PC). Measured over the 32 shipped levels, no
//   level ever ships solver bodies without a real raycast structure -- 0 of 32 -- so a roster that
//   carried one row and not the other would let a stage emit exactly the half-collidable level
//   that pairing forbids.
constexpr std::string_view kPhysicsResourceSpec = "SR-FMT-CPHYSICSRESOURCEWIN10";
constexpr std::string_view kBvhResourceSpec = "SR-FMT-CBVHRESOURCEWIN10";

constexpr std::string_view kFlatShape = "CComponentResource<XCD,0> = CTableXT<SProperties>";

struct Tables {
    std::deque<std::string>            spec_names;   // stable addresses: the views point into it
    std::deque<std::vector<SlotSpec>>  hand_slots;   // same reason
    std::deque<std::vector<ChildTableSpec>> hand_children;   // same reason
    std::deque<ElementSpec>            hand_records;  // same reason: a layout's `record` points here
    std::vector<SpecEntry>             roster;
    std::vector<CrLayout>              layouts;
    std::vector<ElementSpec>           elements;
};

std::string spec_id_for(std::string_view type_name) {
    std::string out = "SR-FMT-";
    for (char c : type_name) {
        out += static_cast<char>(c >= 'a' && c <= 'z' ? c - 'a' + 'A' : c);
    }
    return out;
}

const Tables& tables() {
    static const Tables t = [] {
        // ★ APPEND ONLY. `roster()` is INDEX-ADDRESSED — `spec_by_name` returns the row's ordinal
        //   and `persistence/snapshot.cpp` writes that ordinal into the project file as a bare u32
        //   with no name beside it. Inserting a row anywhere but the end re-points every saved
        //   project's OpaqueBody at a different layout, silently. Adding a CR type still shifts the
        //   four non-CR ids appended after this loop, which no ordering here can avoid; that is
        //   recorded as an open defect in our notes rather
        //   than repaired from this file, because the fix belongs to the project format.
        std::vector<CrRow> rows{
            {"CTransformCRWin10", kFlatShape, 56, 0, kFlatTransform, &kTransform},
        };
        for (std::string_view type_name : kBaseOnlyTypes) {
            rows.push_back({type_name, kFlatShape, 56, 0, kFlatBase, &kBase});
        }
        // The geometry-bearing four. for the
        // derivation, the citations and the ablation survivors.
        rows.push_back({"CStaticInstanceModelCRWin10",
                        "SncaComponentData::SCombined<NRadEngine::SStaticInstanceModelCD>", 680, 11,
                        kStaticInstanceModelSlots, &kSimRecord});
        rows.push_back({"CLevelAABBCRWin10",
                        "CComponentResource<NRadEngine::SLevelAABBCD,0> = CTableXT<SProperties>",
                        56, 0, kFlatAabb, &kAabb});
        rows.push_back({"CBoundingSphereCRWin10",
                        "CComponentResource<NRadEngine::SBoundingSphereCD,0> = CTableXT<SProperties>",
                        56, 0, kFlatSphere, &kSphere});
        rows.push_back({"CTextureStreamingCRWin10",
                        "CComponentResource<NRadEngine::STextureStreamingCD,0> = CTableXT<SProperties>",
                        56, 0, kFlatTex, &kTex});

        Tables built;
        // The generated element table goes down FIRST: the element indices its slots embed are
        // indices into exactly this vector, so anything appended has to come after it.
        for (const ElementSpec& element : generated::elements()) built.elements.push_back(element);
        const auto hand_base = static_cast<u32>(built.elements.size());
        for (const ElementSpec& element : kHandWritten) built.elements.push_back(element);
        for (const CrLayout& layout : generated::layouts()) {
            built.spec_names.push_back(std::string(layout.spec_name));
            built.layouts.push_back(layout);
        }
        for (const CrRow& row : rows) {
            // A hand-written row's slot names its element by index too, and that index is only
            // known once the generated table has been laid down.
            std::vector<SlotSpec>& slots = built.hand_slots.emplace_back(row.slots.begin(),
                                                                        row.slots.end());
            for (SlotSpec& slot : slots) slot.element += hand_base;
            built.spec_names.push_back(spec_id_for(row.type_name));
            built.layouts.push_back({row.type_name, built.spec_names.back(), row.engine_struct,
                                     row.header_size, row.spine_slot, slots, {}, row.record});
        }
        // Only now is the element vector final, so only now can a layout point at it: a span taken
        // before the last push_back would dangle.
        for (CrLayout& layout : built.layouts) layout.elements = built.elements;
        // The non-CR resource types this wave decodes. Their layouts live in their own codecs
        // because they are not tables of records; the roster still carries their LOCK state, which
        // is what `package-artifacts-locked` reads off the emitted index.
        for (std::string_view type_name :
             {kActorDataType, kComponentSpaceType, kArchiveType, kLevelInfoType}) {
            built.spec_names.push_back(spec_id_for(type_name));
        }
        // ★ THE PER-LEVEL LOOK, APPENDED LAST because this roster is index-addressed. Its id is
        //   the LITERAL `kPostProcessSpec`, not `spec_id_for(kPostProcessType)`: the resource-kind
        //   table declares SR-FMT-POSTPROCESS, and a derived SR-FMT-CGFSEFFECTSRESOURCEWIN10 would
        //   resolve to nothing while looking perfectly reasonable in this file.
        built.spec_names.push_back(std::string(kPostProcessSpec));
        // The static world mesh. Its layout lives in its own codec (src/codecs/mesh_encoder.cpp),
        // like the four non-CR rows above; the roster carries the LOCK state that
        // `package-artifacts-locked` reads off the emitted index.
        //
        // APPENDED LAST, and the id is the LITERAL string the emitting stage looks up. Deriving it
        // with `spec_id_for` would be correct today and is still the wrong call: the id a consumer
        // resolves must be the id written here, and a derived one drifts the moment either side's
        // naming rule moves. `mesh_encoder_tests` asserts the two agree.
        built.spec_names.push_back(std::string(kMeshResourceSpec));
        // The texture pixels, appended after the mesh row for the same reason: this roster
        // is index-addressed and a project file stores the ordinal.
        built.spec_names.push_back(std::string(kTextureResourceSpec));
        // The collision pair, appended after the texture row for the same reason: this roster is
        // index-addressed and a project file stores the ordinal, so a new row goes at the END and
        // nowhere else. Appending here moves no existing ordinal, which `spec_identity_tests`
        // asserts by name rather than by argument.
        built.spec_names.push_back(std::string(kPhysicsResourceSpec));
        built.spec_names.push_back(std::string(kBvhResourceSpec));
        // The two placement files, modelled as their stock bytes plus the actor pairing.
        built.spec_names.push_back("SR-FMT-CGSCENERESOURCEWIN10");
        built.spec_names.push_back("SR-FMT-CGSTATICINSTANCERESOURCEWIN10");

        // ── X3: THE GAMEPLAY TABLES, APPENDED LAST ─────────────────────────────────────────────
        // Hand-written rather than regenerated from cr_shapes.gen.cpp: the generated rows go down
        // first, so a regeneration would move every later ordinal a project file has stored.
        // All four are flat tables (Attach(56), one CTableXT<SProperties>, EOF). Offsets are the
        // [WIN] inspectors': SR15SpawnPointCD, SR15FlagCD, SR15FlagBaseCD, SR15TriggerCD.
        // COBB is pos Vec3 + rot Quat + half Vec3 and CSphere
        // is centre Vec3 + radius; ValueKind is frozen without either, so each
        // is declared as its members. SActorComponentPair is nodeid + type + pad.
        {
            static constexpr FieldSpec kSpawnPointFields[] = {
                {kFieldInstanceName, "name",            VK::Sym, 0,  8},
                {kFieldActorNodeId,  "actornodeid",     VK::Sym, 8,  8},
                {FieldId{16},        "actorid",         VK::U32, 16, 2},
                {FieldId{17},        "numpooled",       VK::U32, 18, 2},
                {FieldId{18},        "lookup_flags",    VK::U32, 20, 4},
                // bit 16 Primary, bit 32 PrimaryCandidate, on top of the four shared bits.
                {FieldId{19},        "component_flags", VK::U32, 24, 4},
                {FieldId{20},        "props_pad28",     VK::U32, 28, 4},
                {FieldId{21},        "checkpointevent", VK::Sym, 32, 8},
                {FieldId{22},        "id",              VK::U32, 40, 2},
                {FieldId{23},        "pad42",           VK::U32, 42, 2},
                {FieldId{24},        "pad44",           VK::U32, 44, 4},
            };
            static constexpr FieldSpec kFlagFields[] = {
                {kFieldInstanceName, "name",                 VK::Sym, 0,  8},
                {kFieldActorNodeId,  "actornodeid",          VK::Sym, 8,  8},
                {FieldId{16},        "actorid",              VK::U32, 16, 2},
                {FieldId{17},        "numpooled",            VK::U32, 18, 2},
                {FieldId{18},        "lookup_flags",         VK::U32, 20, 4},
                {FieldId{19},        "component_flags",      VK::U32, 24, 4},
                {FieldId{20},        "props_pad28",          VK::U32, 28, 4},
                {FieldId{21},        "teamid",               VK::U32, 32, 2},
                {FieldId{22},        "pad34",                VK::U32, 34, 2},
                {FieldId{23},        "pad36",                VK::U32, 36, 4},
                {FieldId{24},        "homebaseactor.nodeid", VK::Sym, 40, 8},
                {FieldId{25},        "homebaseactor.type",   VK::U32, 48, 4},
                {FieldId{26},        "homebaseactor.pad12",  VK::U32, 52, 4},
            };
            static constexpr FieldSpec kFlagBaseFields[] = {
                {kFieldInstanceName, "name",                    VK::Sym,  0,   8},
                {kFieldActorNodeId,  "actornodeid",             VK::Sym,  8,   8},
                {FieldId{16},        "actorid",                 VK::U32,  16,  2},
                {FieldId{17},        "numpooled",               VK::U32,  18,  2},
                {FieldId{18},        "lookup_flags",            VK::U32,  20,  4},
                {FieldId{19},        "component_flags",         VK::U32,  24,  4},
                {FieldId{20},        "props_pad28",             VK::U32,  28,  4},
                {FieldId{21},        "teamid",                  VK::U32,  32,  2},
                {FieldId{22},        "pad34",                   VK::U32,  34,  2},
                {FieldId{23},        "pad36",                   VK::U32,  36,  4},
                {FieldId{24},        "respawnbox.pos",          VK::Vec3, 40,  12},
                {FieldId{25},        "respawnbox.rot",          VK::Quat, 52,  16},
                {FieldId{26},        "respawnbox.half",         VK::Vec3, 68,  12},
                {FieldId{27},        "respawnsphere.centre",    VK::Vec3, 80,  12},
                {FieldId{28},        "respawnsphere.radius",    VK::F32,  92,  4},
                {FieldId{29},        "goalsphere.centre",       VK::Vec3, 96,  12},
                {FieldId{30},        "goalsphere.radius",       VK::F32,  108, 4},
                {FieldId{31},        "shotongoalsphere.centre", VK::Vec3, 112, 12},
                {FieldId{32},        "shotongoalsphere.radius", VK::F32,  124, 4},
                {FieldId{33},        "goalbox.pos",             VK::Vec3, 128, 12},
                {FieldId{34},        "goalbox.rot",             VK::Quat, 140, 16},
                {FieldId{35},        "goalbox.half",            VK::Vec3, 156, 12},
                {FieldId{36},        "scorezone0.centre",       VK::Vec3, 168, 12},
                {FieldId{37},        "scorezone0.radius",       VK::F32,  180, 4},
                {FieldId{38},        "scorezone1.centre",       VK::Vec3, 184, 12},
                {FieldId{39},        "scorezone1.radius",       VK::F32,  196, 4},
                {FieldId{40},        "scorezone2.centre",       VK::Vec3, 200, 12},
                {FieldId{41},        "scorezone2.radius",       VK::F32,  212, 4},
            };
            static constexpr FieldSpec kTriggerFields[] = {
                {kFieldInstanceName, "name",                     VK::Sym, 0,  8},
                {kFieldActorNodeId,  "actornodeid",              VK::Sym, 8,  8},
                {FieldId{16},        "actorid",                  VK::U32, 16, 2},
                {FieldId{17},        "numpooled",                VK::U32, 18, 2},
                {FieldId{18},        "lookup_flags",             VK::U32, 20, 4},
                {FieldId{19},        "component_flags",          VK::U32, 24, 4},
                {FieldId{20},        "props_pad28",              VK::U32, 28, 4},
                {FieldId{21},        "lefttriggeractor.nodeid",  VK::Sym, 32, 8},
                {FieldId{22},        "lefttriggeractor.type",    VK::U32, 40, 4},
                {FieldId{23},        "lefttriggeractor.pad12",   VK::U32, 44, 4},
                {FieldId{24},        "righttriggeractor.nodeid", VK::Sym, 48, 8},
                {FieldId{25},        "righttriggeractor.type",   VK::U32, 56, 4},
                {FieldId{26},        "righttriggeractor.pad12",  VK::U32, 60, 4},
                {FieldId{27},        "inputthreshold",           VK::F32, 64, 4},
                {FieldId{28},        "pad68",                    VK::U32, 68, 4},
            };
            static constexpr ElementSpec kGameplayElements[] = {
                {"SR15SpawnPointCD::SProperties", 48, 8, kSpawnPointFields, {}, {}},
                {"SR15FlagCD::SProperties", 56, 8, kFlagFields, {}, {}},
                {"SR15FlagBaseCD::SProperties", 216, 8, kFlagBaseFields, {}, {}},
                {"SR15TriggerCD::SProperties", 72, 8, kTriggerFields, {}, {}},
            };
            static constexpr std::string_view kGameplayTypes[] = {
                kSpawnPointType, kFlagType, kFlagBaseType, kTriggerType};
            static constexpr std::string_view kGameplayStructs[] = {
                "CComponentResource<NRadGame::SR15SpawnPointCD,0> = CTableXT<SProperties>",
                "CComponentResource<NRadGame::SR15FlagCD,0> = CTableXT<SProperties>",
                "CComponentResource<NRadGame::SR15FlagBaseCD,0> = CTableXT<SProperties>",
                "CComponentResource<NRadGame::SR15TriggerCD,0> = CTableXT<SProperties>",
            };
            const auto first = static_cast<u32>(built.elements.size());
            for (u32 i = 0; i < std::size(kGameplayElements); ++i) {
                built.elements.push_back(kGameplayElements[i]);
                std::vector<SlotSpec>& slots = built.hand_slots.emplace_back(
                    std::vector<SlotSpec>{{"properties", 0, SlotRole::Spine, first + i, 0, 0, 0}});
                built.spec_names.push_back(spec_id_for(kGameplayTypes[i]));
                built.layouts.push_back({kGameplayTypes[i], built.spec_names.back(),
                                         kGameplayStructs[i], 56, 0, slots, {},
                                         &kGameplayElements[i]});
            }
            // The element vector grew, so every layout's span is re-taken.
            for (CrLayout& layout : built.layouts) layout.elements = built.elements;
        }
        // Visibility and the occluder table, modelled as their stock bytes (occluders minus the level hash).
        built.spec_names.push_back("SR-FMT-CGVISIBILITYRESOURCEWIN10");
        built.spec_names.push_back("SR-FMT-COCCLUDERMESHCRWIN10");
        // X5: the collision material map, derived with CBVH at export. Appended last.
        built.spec_names.push_back("SR-FMT-CMATERIALTYPESBVHRESOURCEWIN10");
        // The authored material (M3b), appended after X5's row: the roster is index-addressed.
        built.spec_names.push_back("SR-FMT-CGMATERIALRESOURCEWIN10");
        // L1c: the lightmap UV pool, appended to at export for props the level never baked.
        built.spec_names.push_back("SR-FMT-0XDD3FF9850E4EED35");
        // PH0: the physics-object tables (physics_layouts.cpp), appended after L1c's row for the
        // same reason as every row above.
        // A flat table part (detail::FlatTableGroup): one CTableXT<SProperties> record per table, as the
        // table's only (Spine) slot. detail::append_flat_part re-bases every nested-table index, in the
        // records and in the child elements alike, from the part's child_elements into cr_elements().
        const auto append_part = [&built](const detail::FlatTableGroup& part) {
            for (const detail::AppendedTable& row :
                 detail::append_flat_part(part, {built.elements, built.hand_children, built.hand_records})) {
                std::vector<SlotSpec>& slots = built.hand_slots.emplace_back(
                    std::vector<SlotSpec>{{"properties", 0, SlotRole::Spine, row.element, 0, 0, 0}});
                built.spec_names.push_back(spec_id_for(row.table->type_name));
                built.layouts.push_back({row.table->type_name, built.spec_names.back(), row.table->engine_struct, 56, 0, slots, {},
                                         row.record});
            }
            for (CrLayout& layout : built.layouts) layout.elements = built.elements;
        };
        append_part({detail::physics_tables(), detail::physics_child_elements()});
        // IMPFIX: the per-model texture-streaming list the mesh stage writes beside each authored
        // model (texture_streaming.hpp), appended after PH0's rows for the same reason.
        built.spec_names.push_back("SR-FMT-CGTEXTURESTREAMINGRESOURCEWIN10");

        // The layout groups (layout_groups.hpp), one file per packet, appended after every
        // row above in ordinal order, because the roster is index-addressed. An empty group adds nothing.
        for (const detail::LayoutGroup& group : detail::layout_groups()) {
            for (const detail::FlatTableGroup& part : group.parts) append_part(part);
        }
        // GLR-2a: CGameLevelResource, emitted by its own codec (codecs/game_level_shapes.cpp) whether the
        // level carries one or not. Appended after the groups: the roster is index-addressed.
        built.spec_names.push_back("SR-FMT-CGAMELEVELRESOURCEWIN10");
        // SCREENUI: CR15PointerInterfaceCR, a base-only record like kBaseOnlyTypes (3 files / 139 stock rows conform), so a
        // duplicated screen gets its own row: the game fails the level when a canvas's actor has none. Appended after
        // GLR-2a's row rather than listed in kBaseOnlyTypes: the roster is index-addressed.
        {
            std::vector<SlotSpec>& slots = built.hand_slots.emplace_back(std::begin(kFlatBase), std::end(kFlatBase));
            for (SlotSpec& slot : slots) slot.element += hand_base;
            built.spec_names.push_back(spec_id_for("CR15PointerInterfaceCRWin10"));
            built.layouts.push_back({"CR15PointerInterfaceCRWin10", built.spec_names.back(), kFlatShape, 56, 0, slots, {}, &kBase});
            for (CrLayout& layout : built.layouts) layout.elements = built.elements;
        }
        // PFX-A1: an effect fork's two files, modelled as their stock bytes with located table rows rewritten
        // (codecs/particle_effect_edit.cpp). Appended after SCREENUI's row: the roster is index-addressed.
        built.spec_names.push_back("SR-FMT-CGPARTICLEEFFECTRESOURCEWIN10");
        built.spec_names.push_back("SR-FMT-CGPARTICLEEFFECTRESOURCEWIN10GPU");
        // SCREENS13: CR15PointerMeshCR, the surface the game builds for a screen that takes buttons (3 files / 139
        // stock rows). A CR15PointerInterfaceCR needs one on its actor (cr15pointerinterfacecs.cpp:80), so a copied
        // screen gets its own row. The two symbols name components of the actor.
        {
            static constexpr FieldSpec kPointerMeshFields[] = {
                {kFieldInstanceName, "name",            VK::Sym, 0,  8},
                {kFieldActorNodeId,  "actornodeid",     VK::Sym, 8,  8},
                {FieldId{16},        "actorid",         VK::U32, 16, 2},
                {FieldId{17},        "numpooled",       VK::U32, 18, 2},
                {FieldId{18},        "lookup_flags",    VK::U32, 20, 4},
                {FieldId{19},        "component_flags", VK::U32, 24, 4},
                {FieldId{20},        "props_pad28",     VK::U32, 28, 4},
                {FieldId{21},        "width",           VK::F32, 32, 4},
                {FieldId{22},        "height",          VK::F32, 36, 4},
                {FieldId{23},        "angle",           VK::F32, 40, 4},
                {FieldId{24},        "planes",          VK::U32, 44, 4},
                {FieldId{25},        "word48",          VK::U32, 48, 4},
                {FieldId{26},        "pivot.x",         VK::F32, 52, 4},
                {FieldId{27},        "pivot.y",         VK::F32, 56, 4},
                {FieldId{28},        "pad60",           VK::U32, 60, 4},
                {FieldId{29},        "symbol64",        VK::Sym, 64, 8},
                {FieldId{30},        "overridetexture", VK::Sym, 72, 8},
            };
            static constexpr ElementSpec       kPointerMesh{"SR15PointerMeshCD::SProperties", 80, 8, kPointerMeshFields, {}, {}};
            static constexpr detail::FlatTable kPointerMeshTables[] = {
                {"CR15PointerMeshCRWin10", "CComponentResource<NRadGame::SR15PointerMeshCD,0> = CTableXT<SProperties>", &kPointerMesh}};
            append_part({kPointerMeshTables, {}});
        }

        for (const std::string& name : built.spec_names) {
            built.roster.push_back({name, SpecState::Locked});
        }
        return built;
    }();
    return t;
}

}  // namespace

std::span<const SpecEntry> roster() noexcept { return tables().roster; }

std::optional<SpecId> spec_by_name(std::string_view name) noexcept {
    const std::span<const SpecEntry> rows = roster();
    for (std::size_t i = 0; i < rows.size(); ++i) {
        if (rows[i].name == name) return SpecId{static_cast<u32>(i)};
    }
    return std::nullopt;
}

std::string_view spec_name(SpecId id) noexcept {
    const std::span<const SpecEntry> rows = roster();
    const auto index = static_cast<std::size_t>(static_cast<u32>(id));
    return index < rows.size() ? rows[index].name : std::string_view{};
}

SpecState state(SpecId id) noexcept {
    const std::span<const SpecEntry> rows = roster();
    const auto index = static_cast<std::size_t>(static_cast<u32>(id));
    return index < rows.size() ? rows[index].state : SpecState::UnverifiedClaim;
}

std::span<const CrLayout>    cr_layouts() noexcept { return tables().layouts; }
std::span<const ElementSpec> cr_elements() noexcept { return tables().elements; }

ResourceTypeHash type_key_of_name(std::string_view type_name) noexcept {
    return static_cast<ResourceTypeHash>(static_cast<u64>(rad_hash(type_name)));
}

ResourceTypeHash type_key_of(const CrLayout& layout) noexcept {
    return type_key_of_name(layout.type_name);
}

CsNameHash system_key_of(const CrLayout& layout) noexcept {
    return static_cast<CsNameHash>(static_cast<u64>(rad_hash(layout.type_name)));
}

namespace {
// A type and its system share one hash, the type name's. Asked for every component of every object.
const CrLayout* cr_layout_by_name_hash(u64 hash) noexcept {
    static const std::unordered_map<u64, const CrLayout*> by_hash = [] {
        std::unordered_map<u64, const CrLayout*> out;
        for (const CrLayout& layout : cr_layouts()) out.try_emplace(static_cast<u64>(rad_hash(layout.type_name)), &layout);
        return out;
    }();
    const auto found = by_hash.find(hash);
    return found != by_hash.end() ? found->second : nullptr;
}
}  // namespace

const CrLayout* cr_layout_for_type(ResourceTypeHash type) noexcept { return cr_layout_by_name_hash(static_cast<u64>(type)); }
const CrLayout* cr_layout_for_system(CsNameHash system) noexcept { return cr_layout_by_name_hash(static_cast<u64>(system)); }

namespace {

// Every element tiles [0, size) exactly, counting its nested descriptors as the 56 and 32 bytes
// they occupy. A hole is a byte the codec would drop on the floor, so it is Blocking rather than
// advisory: a dropped byte re-authors to a different file with no diagnostic at all.
void check_element(Status& status, const ElementSpec& element, std::string_view owner,
                   std::string_view spec) {
    std::vector<u8> covered(element.size, 0);
    const auto claim = [&](u32 at, u32 size, std::string_view what) {
        if (at + size > element.size) {
            status.add({Severity::Blocking, "REG.LAYOUT.OVERRUN",
                        std::string(owner) + ": '" + std::string(what) + "' runs past the end of "
                            + std::string(element.name),
                        std::string(element.name), std::string(spec)});
            return;
        }
        for (u32 i = at; i < at + size; ++i) {
            if (covered[i] != 0) {
                status.add({Severity::Blocking, "REG.LAYOUT.OVERLAP",
                            std::string(owner) + ": '" + std::string(what) + "' overlaps another "
                                "member of " + std::string(element.name) + " at byte "
                                + std::to_string(i),
                            std::string(element.name), std::string(spec)});
                return;
            }
            covered[i] = 1;
        }
    };
    for (const FieldSpec& field : element.fields) claim(field.byte_offset, field.byte_size, field.name);
    for (const ChildTableSpec& child : element.children) claim(child.desc_offset, 56, child.name);
    for (const MemBlockSpec& block : element.blocks) claim(block.desc_offset, 32, block.name);
    const auto hole = std::find(covered.begin(), covered.end(), u8{0});
    if (hole != covered.end()) {
        status.add({Severity::Blocking, "REG.LAYOUT.GAP",
                    std::string(owner) + ": " + std::string(element.name) + " leaves byte "
                        + std::to_string(hole - covered.begin()) + " unmodelled",
                    std::string(element.name), std::string(spec)});
    }
}

}  // namespace

Status validate_layouts() {
    Status status;
    const std::span<const ElementSpec> elements = cr_elements();
    for (std::size_t i = 0; i < elements.size(); ++i) {
        check_element(status, elements[i], "element " + std::to_string(i), {});
        for (const ChildTableSpec& child : elements[i].children) {
            if (child.element >= elements.size()) {
                status.add({Severity::Blocking, "REG.LAYOUT.ELEMENT",
                            "nested table '" + std::string(child.name) + "' names element "
                                + std::to_string(child.element) + ", which does not exist",
                            std::string(elements[i].name), {}});
            }
        }
    }
    for (const CrLayout& layout : cr_layouts()) {
        const ElementSpec& record = *layout.record;
        check_element(status, record, layout.type_name, layout.spec_name);
        if (layout.spine_slot >= layout.slots.size()) {
            status.add({Severity::Blocking, "REG.LAYOUT.SPINE",
                        std::string(layout.type_name) + ": the spine slot does not exist",
                        std::string(record.name), std::string(layout.spec_name)});
            continue;
        }
        for (const SlotSpec& slot : layout.slots) {
            if (slot.element >= elements.size()) {
                status.add({Severity::Blocking, "REG.LAYOUT.ELEMENT",
                            std::string(layout.type_name) + ": slot '" + std::string(slot.name)
                                + "' names an element that does not exist",
                            std::string(record.name), std::string(layout.spec_name)});
                continue;
            }
            const ElementSpec& element = elements[slot.element];
            const bool per_row = slot.role == SlotRole::Spine || slot.role == SlotRole::Projection
                                 || slot.role == SlotRole::Column;
            if (per_row && slot.record_offset + element.size > record.size) {
                status.add({Severity::Blocking, "REG.LAYOUT.PROJECTION",
                            std::string(layout.type_name) + ": slot '" + std::string(slot.name)
                                + "' projects outside the record",
                            std::string(record.name), std::string(layout.spec_name)});
            }
            // Every nested table a per-row slot streams must be one the record also holds, at the
            // shifted offset — otherwise a Projection's payload would have nowhere to come from.
            if (per_row) {
                for (const ChildTableSpec& child : element.children) {
                    const u32 want = slot.record_offset + child.desc_offset;
                    const bool found =
                        std::any_of(record.children.begin(), record.children.end(),
                                    [&](const ChildTableSpec& c) {
                                        return c.desc_offset == want && c.element == child.element;
                                    });
                    if (!found) {
                        status.add({Severity::Blocking, "REG.LAYOUT.CHILD",
                                    std::string(layout.type_name) + ": slot '"
                                        + std::string(slot.name) + "' streams a nested table the "
                                        "record does not hold",
                                    std::string(child.name), std::string(layout.spec_name)});
                    }
                }
            }
            if (slot.desc_offset + 56 > layout.header_size) {
                status.add({Severity::Blocking, "REG.LAYOUT.HEADER",
                            std::string(layout.type_name) + ": slot '" + std::string(slot.name)
                                + "' descriptor lies outside the header",
                            std::string(record.name), std::string(layout.spec_name)});
            }
            if (slot.role == SlotRole::Bitmap
                && slot.bit_count_offset + 8 > layout.header_size) {
                status.add({Severity::Blocking, "REG.LAYOUT.HEADER",
                            std::string(layout.type_name) + ": bitmap '" + std::string(slot.name)
                                + "' names a bit_count outside the header",
                            std::string(record.name), std::string(layout.spec_name)});
            }
        }
        for (const HeaderScalarSpec& scalar : layout.scalars) {
            if (scalar.byte_offset + scalar.byte_size > layout.header_size) {
                status.add({Severity::Blocking, "REG.LAYOUT.HEADER",
                            std::string(layout.type_name) + ": scalar '" + std::string(scalar.name)
                                + "' lies outside the header",
                            std::string(record.name), std::string(layout.spec_name)});
            }
        }
    }
    return status;
}

}  // namespace echo::registry
