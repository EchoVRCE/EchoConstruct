#pragma once

// The spec registry: the LOCKED roster, and the per-type layout knowledge every other layer keys
// off. 03 §1 is the rule this implements — *all* per-type knowledge lives in the registry schema,
// not in per-type model classes or per-type codecs. There is ONE codec for a CR table; the types
// differ only by the data below.
//
// SCOPE NOTE. F0-Registry owns the sharded on-disk registry and its promotion pipeline. What lives
// here is the part Wave 1 cannot proceed without: an enumerated roster with a SpecState per entry,
// and per-type record layouts. It is compiled-in data rather than a file read so that no module in
// the export path acquires a filesystem input (`ambient-input-ban`).

#include <optional>
#include <string_view>

#include <echo_contracts.hpp>

namespace echo::registry {

// ── The roster ──────────────────────────────────────────────────────────────────────────────────
struct SpecEntry {
    std::string_view name;                                  // the SR- id
    SpecState        state{SpecState::UnverifiedClaim};
};
std::span<const SpecEntry> roster() noexcept;
std::optional<SpecId>      spec_by_name(std::string_view) noexcept;
std::string_view           spec_name(SpecId) noexcept;

// ── Per-type record layout ──────────────────────────────────────────────────────────────────────
//
// FieldId allocation, so that a mirrored slot and its narrower projection use THE SAME id for the
// same fact (03 §4.0 — one record, N projections, and the second seat is unrepresentable):
//   1   the record's SLOT — its ordinal position in the table. Synthetic (not a byte on disk) and
//       load-bearing: other files index tables by slot (a static instance's model_slot is its
//       CStaticInstanceModelCR slot), so the order is content and must survive a shuffle of the
//       model's containers.
//   2   the record's BITMAP BIT, for SCombined types. Synthetic: the on-disk bitmap words are
//       derived from the per-record bits, so the word array has no second seat.
//   3   SLookup.name        — projected to ComponentInstance::instance_name, not stored as a field.
//   4   SLookup.actornodeid — projected to the owning Actor, not stored as a field.
//   5-7 the record's SECOND, THIRD and FOURTH bitmap bits. CModelCRWin10 ships three bitmaps.
//   8   COPIED FROM, editor-only: on a duplicated static prop, the nodeid of the level prop whose
//       baked lighting it takes; on a copied goal or disc row, the actor it was copied from, which
//       is what lets Delete tell the copy from the level's own host. No seat on disk; the export
//       reads it and the codec never writes it.
//   9   COLLISION PRESET, editor-only: on an imported model's static prop, the codecs::CollisionPreset
//       its collision is exported with. No seat on disk.
//   10  COLLISION SURFACE, editor-only: the CSymbol64 surface type of that collision. No seat on disk.
//   11  PARKED GRAB ROWS, editor-only: on the actor-table row of a physics object made not
//       grabbable, the grab rows it had (persist::author_set_grabbable), so Grabbable on puts back
//       exactly those rows. No seat on disk.
//   12  PARKED SCRIPT ROWS, editor-only: on the actor-table row of an object whose stock script was
//       switched off for the map, the CScriptCR rows it had (persist::author_set_stock_script), so
//       switching it on puts back exactly those rows. No seat on disk.
//   13-15 COLLISION CUSTOM WORDS, editor-only: the flags word, type mask and exclusion mask the export
//       stamps when the collision preset is Custom (codecs::custom_collision_of). No seat on disk.
//   16+ ordinary on-disk fields, numbered in ascending byte offset within the widest projection.
//   1<<20+ the record's VARIABLE-LENGTH tail — the rows of the CTables nested inside the record,
//       numbered sequentially in one fixed walk order (see `kFieldNestedBase`).
inline constexpr FieldId kFieldSlot{1};
inline constexpr FieldId kFieldBitmapBit{2};
inline constexpr FieldId kFieldInstanceName{3};
inline constexpr FieldId kFieldActorNodeId{4};
inline constexpr FieldId kFieldBitmapBit2{5};
inline constexpr u32     kMaxBitmaps = 4;   // bitmap n>0 uses FieldId{kFieldBitmapBit2 + n - 1}
inline constexpr FieldId kFieldCopiedFrom{8};
inline constexpr FieldId kFieldCollisionPreset{9};
inline constexpr FieldId kFieldCollisionSurface{10};
inline constexpr FieldId kFieldParkedGrab{11};
inline constexpr FieldId kFieldParkedScript{12};
inline constexpr FieldId kFieldCollisionCustomFlags{13};
inline constexpr FieldId kFieldCollisionCustomType{14};
// The editor-only fields that hold an id in a U64, shown by name and never as a number (FWR-86): a copy's source
// prop by its nodeid, the collision surface by its symbol.
inline bool field_holds_symbol(FieldId id) noexcept { return id == kFieldCopiedFrom || id == kFieldCollisionSurface; }
inline constexpr FieldId kFieldCollisionCustomExclusion{15};
// COLLISION SHAPE, editor-only: how an imported model's collision is built from its triangles
// (codecs::CollisionShape; absent is Exact). 1-15 are all taken and 16+ are on-disk, so it sits just
// below the nested tail, which no record's leaf numbering reaches. No seat on disk.
inline constexpr FieldId kFieldCollisionShape{(1u << 20) - 1};
// COSMETIC SLOT DEFAULTS, editor-only: on the actor-table row of a cosmetic display, the slot defaults the map
// author picked (codecs::SlotDefaultEdit list, Bytes); the export writes them into the carried
// CR15NetCustomizationCR rows the actor owns. No seat on disk.
inline constexpr FieldId kFieldCosmeticSlots{(1u << 20) - 2};
// CUSTOMIZATION FIELDS, editor-only: on the same row, the model names and scalars of the display's
// CR15NetCustomizationCR row the map author changed (codecs::CustomizationEdit list, Bytes). No seat on disk.
inline constexpr FieldId kFieldCustomizationEdits{(1u << 20) - 3};
// ZONE REFERENCE, editor-only: on a trigger zone's row, the pose its object had when the zone's stored shapes were right
// in the world (a Trs, Bytes; codecs/zone_frames.hpp). No seat on disk.
inline constexpr FieldId kFieldZoneReference{(1u << 20) - 4};

// ★ THE VARIABLE-LENGTH TAIL. A record is not always fixed-size: an `SPlatformCD::SInitData` holds
//   four `CTable`s of spline data, an `SScriptCD::SProperties` holds twelve tables of script
//   variable bindings, and `SRxAICD::SReaction` holds a table of ITSELF. Those rows are content an
//   editor must hold, and `ComponentInstance` carries only `(FieldId, FieldValue)` pairs.
//
//   So the tail is FLATTENED into that pair list, in ONE walk order both codec directions share:
//   children of the record in ascending descriptor offset, then its CMemBlocks; per child table
//   `count, capacity, grow_chunk, alignment, flags`, then each row's own leaf fields followed by
//   that row's own tail, recursively. Ids run sequentially from `kFieldNestedBase`, so the stream
//   is self-describing given the layout and survives the canonical FieldId sort.
//
//   NOTHING here is a byte blob: every leaf is a typed FieldValue of the kind the element declares.
//   The one exception is an element's fixed inline char array (SScriptCD::SStringData::value is
//   `char[64]`), which is a Bytes field because that is what it is on disk.
inline constexpr FieldId kFieldNestedBase{1u << 20};

struct FieldSpec {
    FieldId          id{};
    std::string_view name;
    ValueKind        kind{ValueKind::U32};
    u32              byte_offset{};     // within the widest projection
    u32              byte_size{};       // 1, 2, 4, 8, 12, 16 or an inline array's width
};

// A nested CTable<T> / CTableXT<T> descriptor that lives INSIDE an element.
struct ChildTableSpec {
    std::string_view name;
    u32              desc_offset{};   // within the containing element
    u32              element{};       // index into cr_elements(); MAY name its own container
};

// A nested NRadEngine::CMemBlock (32 B): `size` raw bytes, aligned to the block's OWN alignment
// with no floor, and no alignment step at all when that alignment is 0.
// [CPointerFixupInspector::InspectMemBlock]
struct MemBlockSpec {
    std::string_view name;
    u32              desc_offset{};
};

struct ElementSpec {
    std::string_view                name;
    u32                             size{};   // sizeof(T)
    u32                             align{};  // alignof(T) — LAW D2's floor for this element
    std::span<const FieldSpec>      fields;   // with `children` and `blocks`, tiles [0, size) exactly
    std::span<const ChildTableSpec> children;
    std::span<const MemBlockSpec>   blocks;
};

// The interned element table. Elements are named by INDEX rather than by pointer because the graph
// is genuinely cyclic: `SRxAICD::SReaction` holds a `CTable<SReaction>` of its own sub-reactions.
std::span<const ElementSpec> cr_elements() noexcept;

// What one descriptor slot in a CR file's fixed header is, relative to the model's record.
//
//   Spine        the record itself; `record_offset` is 0
//   Projection   a byte range of the record that the file lays out a SECOND time. It holds no model
//                state of its own and is re-emitted from the record, so a file whose two copies
//                disagree is UNREPRESENTABLE rather than merely rejected (03 §4.0)
//   Column       one element per row in its own payload, not a range of the spine — a parallel
//                array. Its fields extend the record past the spine's end
//   Bitmap       CTable<unsigned long long> paired with a `bit_count` scalar at desc_offset+56:
//                one BIT per row, and the words are derived from the bits
//   Independent  a table whose row count is NOT the record count. Table-level state, carried on the
//                type's state resource rather than on any one record
enum class SlotRole : u8 { Spine, Projection, Column, Bitmap, Independent };

struct SlotSpec {
    std::string_view name;
    u32              desc_offset{};
    SlotRole         role{SlotRole::Spine};
    u32              element{};           // index into cr_elements()
    u32              record_offset{};     // Spine/Projection/Column: where it sits in the record
    u32              bit_count_offset{};  // Bitmap: the header offset of its u64 bit_count
    u32              bitmap_index{};      // Bitmap: 0-based
};

// A plain scalar in the fixed header that is NOT a bitmap's derived `bit_count` —
// CCheckpointCRWin10's `primarycheckpoint` is one. Table-level state.
struct HeaderScalarSpec {
    std::string_view name;
    u32              byte_offset{};
    u32              byte_size{};
};

struct CrLayout {
    std::string_view                  type_name;      // "CTransformCRWin10" — hashed for the type key
    std::string_view                  spec_name;      // the SR- id of this layout
    std::string_view                  engine_struct;  // the engine type the header shape comes from
    u32                               header_size{};  // per TYPE: 56, 176, 232, 240, 288 … 624
    u32                               spine_slot{};   // index into `slots`
    std::span<const SlotSpec>         slots;          // header order, which IS stream order
    std::span<const HeaderScalarSpec> scalars;
    const ElementSpec*                record{};       // the widest projection — what the model holds
    // The element table the indices above name. It is carried HERE rather than reached through a
    // global so that the layout is self-contained — which is also what lets a harness author
    // against a DELIBERATELY WRONG element table and require the bytes to stop matching stock.
    std::span<const ElementSpec>      elements;
};

// The 41 level-keyed opaque CR types, ported from the byte-exact codecs in `recon/opaque/` by
// `tests/gen/emit_cr_shapes.py`. It is GENERATED so that a correction made in recon/ reaches this
// table by re-running the port rather than by hand-editing C++ — and it is generated INTO the tree
// and checked in, so the product build reads data, never a script. Its elements are the first
// entries of `cr_elements()`, which is what keeps the indices it embeds valid.
namespace generated {
std::span<const ElementSpec> elements() noexcept;
std::span<const CrLayout>    layouts() noexcept;
}  // namespace generated

std::span<const CrLayout> cr_layouts() noexcept;
const CrLayout* cr_layout_for_type(ResourceTypeHash) noexcept;
const CrLayout* cr_layout_for_system(CsNameHash) noexcept;

// Every declared layout tiles its record exactly and every slot projection lies inside it. A
// violation is a programming error in the table above, so it is reported once at startup rather
// than producing a codec that silently drops bytes.
Status validate_layouts();

// The component-system key a CR type's instances carry.
//
// The model keys a component instance by its CR TYPE identity, rad_hash("<type>Win10"), which is
// stable and distinct per type. It is NOT the key the level's component space declares; that is
// rad_hash(<CS friendly name>) from the registry's name table (CShapeCS => "ncaShape"), and the
// bridge between the two is codecs::component_space_key.
CsNameHash       system_key_of(const CrLayout&) noexcept;
ResourceTypeHash type_key_of(const CrLayout&) noexcept;
ResourceTypeHash type_key_of_name(std::string_view type_name) noexcept;

// The non-CR resource types the Wave-1 slice decodes, by their engine type name.
inline constexpr std::string_view kActorDataType      = "CActorDataResourceWin10";
inline constexpr std::string_view kComponentSpaceType = "CComponentSpaceResourceWin10";
inline constexpr std::string_view kArchiveType        = "carchiveresourceWin10";
inline constexpr std::string_view kLevelInfoType      = "CGameLevelInfoResourceWin10";
// ★ THE PER-LEVEL LOOK. `CGFullScreenEffectSettings`, 1,416 bytes, one per level.
//   ★★ ITS SPEC ID IS NOT DERIVED FROM ITS TYPE NAME AND THAT IS DELIBERATE.
//      `spec_id_for()` would yield SR-FMT-CGFSEFFECTSRESOURCEWIN10, while the resource-kind
//      table in document-model declares SR-FMT-POSTPROCESS. Two spellings of the same layout
//      means `spec_by_name` resolves to nothing and the resource silently stops being emittable,
//      which is the exact failure shape this packet spent a day hunting. Both live here, and a
//      check asserts they agree with the document-model table rather than trusting them to.
inline constexpr std::string_view kPostProcessType    = "CGFSEffectsResourceWin10";
inline constexpr std::string_view kPostProcessSpec    = "SR-FMT-POSTPROCESS";

// The gameplay tables (X3). `CR15TriggerCR` is the controller-trigger binding of the combat
// levels (`lefttriggeractor`, `righttriggeractor`, `inputthreshold`), not a trigger volume.
inline constexpr std::string_view kSpawnPointType = "CR15SpawnPointCRWin10";
inline constexpr std::string_view kFlagType       = "CR15FlagCRWin10";
inline constexpr std::string_view kFlagBaseType   = "CR15FlagBaseCRWin10";
inline constexpr std::string_view kTriggerType    = "CR15TriggerCRWin10";
inline constexpr std::string_view kFrisbeeType    = "CR15FrisbeeCRWin10";

}  // namespace echo::registry
