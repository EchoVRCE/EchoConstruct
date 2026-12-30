#pragma once

// What the assembler is allowed to know about formats.
//
// ★ WHY THIS FACADE EXISTS (design defect D-18, WAVE1_REPORT.md §Defects).
//    `04` §6 requires the integrity stage to assert `registry::state(spec) == Locked` in the
//    product, and stage 4 has to enumerate the CR types it emits — both of which are spec-registry
//    facts. `contracts/layers.txt` does NOT grant `assembler -> spec-registry`. Rather than reach
//    across an edge the graph forbids (which `layer-check` cannot see, because document-model and
//    codecs both pull spec-registry in transitively), the assembler talks to `codecs`, which the
//    graph does grant it and which legitimately owns per-type layout knowledge.

#include <functional>
#include <optional>
#include <span>
#include <string_view>

#include <echo/codecs/tables.hpp>
#include <echo/codecs/table_edits.hpp>

namespace echo::codecs {

// ── FMT-Laws, reachable from outside the byte firewall ──────────────────────────────────────────
// The rules live in codec_bytes/rad_table.hpp, which only `codecs` may include. These are the same
// functions, exposed so a harness can assert the laws directly — including the ones no file in the
// stock corpus can falsify, which is exactly how the three retracted laws survived a "verified"
// round-trip in the first place.
struct DescriptorFacts {
    u64 size{};
    u64 capacity{};
    u64 count{};
    u32 alignment{};
};
std::optional<u64> law_entry_size(const DescriptorFacts&) noexcept;
std::size_t        law_payload_align(const DescriptorFacts&, u32 elem_align) noexcept;
std::size_t        law_align_up(std::size_t cursor, std::size_t alignment) noexcept;

// ★★ ABSENCE HAS TO BE REPRESENTABLE, AND `SpecId{0}` CANNOT REPRESENT IT. Row 0 of the roster is a
//    real LOCKED layout like every other row, so a lookup that "failed" to `SpecId{0}` did not fail
//    at all — it attributed the artifact to whichever type happens to sit at index 0, which is a
//    misnomer no downstream check can see, because the value it produces is a perfectly valid one.
//    The roster is index-addressed and bounded by its own length, so the one u32 that can never
//    become a row is the one past every possible end: `spec_display_name(kNoSpec)` is empty and
//    `spec_is_locked(kNoSpec)` is false, which turns a missing spec into a refusal at every sink.
inline constexpr SpecId kNoSpec{0xFFFFFFFFu};

// One CR component table the assembler can emit.
struct CrEmitter {
    std::string_view type_name;
    ResourceTypeHash type{};
    CsNameHash       system{};
    SpecId           layout{kNoSpec};
};

std::span<const CrEmitter> cr_emitters() noexcept;
const CrEmitter* cr_emitter_for_system(CsNameHash) noexcept;
const CrEmitter* cr_emitter_for_type(ResourceTypeHash) noexcept;

// One level-scoped resource that is not a table of component records.
struct ResourceEmitter {
    std::string_view type_name;
    ResourceTypeHash type{};
    SpecId           layout{kNoSpec};
};

const ResourceEmitter& actor_table_emitter() noexcept;
const ResourceEmitter& component_space_emitter() noexcept;
const ResourceEmitter& level_info_emitter() noexcept;
// The per-level look, CGFullScreenEffectSettings. Its layout id is SR-FMT-POSTPROCESS, declared
// rather than derived from the type name -- see emitters.cpp.
const ResourceEmitter& post_process_emitter() noexcept;

bool             spec_is_locked(SpecId) noexcept;
std::string_view spec_display_name(SpecId) noexcept;

// ★ THE STABLE IDENTITY OF A LAYOUT SPEC IS ITS NAME, NEVER ITS SpecId. A SpecId is the roster
//   row's ORDINAL and it moves the moment a type is inserted, sorted, removed or regenerated;
//   the SR- name is the roster's own primary key and is fixed for the life of the type. Anything
//   that has to survive being written down — a project file, a report, a pin — stores the NAME and
//   resolves it back through here. `nullopt` means this build has no such spec, which is a finding
//   to report, never a default to fall back on.
std::optional<SpecId> spec_id_of_name(std::string_view) noexcept;

// Every declared layout tiles its record exactly. A violation is a programming error in the layout
// table, reported once rather than silently dropping bytes.
Status validate_layouts();

// The two synthetic field ids a component instance carries: its row's ordinal position (the
// slot==index law) and, for SCombined types, its bit in the table's bitmap. Both are content that
// has no second seat on disk — the bitmap WORDS are derived from the per-record bits.
FieldId slot_field() noexcept;
FieldId bitmap_bit_field() noexcept;

// A duplicated static prop's provenance (registry::kFieldCopiedFrom, a U64 nodeid): the level prop
// whose lightmap rows and word8 the export gives the copy. Editor-only; never encoded.
CsNameHash static_instance_system() noexcept;
CsNameHash system_of_type(std::string_view type_name) noexcept;   // 0 when the registry has no such type

// CInstanceModelCR rows the game draws at rest, shared by the preview's scene and the bake's gather.
// The goal script (script_38965d90ab25e230) shows its actor's highspec row; the lowspec row is never
// drawn on PC. A row on an actor that runs no script is shown when its asset was matched against the
// game frames (PREVIEW_IM.md Round 2), or when the actor is an LOD-region member (CActorRegionLODCR)
// whose surface no runtime UI or texture override fills: the region only culls it by camera position
// (TUBEVIS.md). The rest show runtime UI or are switched by scripts that are not decoded.
inline constexpr u64 kGoalScriptAsset = 0x38965D90AB25E230ull;
inline constexpr u64 kLowspecInstanceModelRow = 0x454D3B7227681961ull;
// A canvas or texture-override actor: the game fills its surfaces at runtime, so the textures it
// carries (placeholder cards) are not what it shows. Bakes keep it as geometry and give it no emission.
bool surface_filled_at_runtime(const model::Actor& actor) noexcept;
bool instance_model_shown_unscripted(const model::Actor& actor, u64 asset) noexcept;
// CModelCR component_flags bit: the row is drawn at rest. A row without it, on an actor that runs no
// script, waits for gameplay to show it.
inline constexpr u32 kModelStartVisible = 0x10;
FieldId    copied_from_field() noexcept;
// Grab rows a physics object made not grabbable keeps (registry::kFieldParkedGrab), on its actor-table row.
FieldId    parked_grab_field() noexcept;
// CScriptCR rows of a stock script switched off for the map (registry::kFieldParkedScript), on the
// actor-table row of the object that ran them.
FieldId    parked_script_field() noexcept;
// A cosmetic display's picked slot defaults (registry::kFieldCosmeticSlots), on its actor-table row.
FieldId    cosmetic_slots_field() noexcept;
// A cosmetic display's edited customization fields (registry::kFieldCustomizationEdits), on its actor-table row.
FieldId    customization_edits_field() noexcept;

// Every field of a type's record at its zero value, in canonical FieldId order, except where zero is not a
// usable state: a transform's orientation.w and scale are 1, its named transform is none (~0), and actorid and
// numpooled are 0xFFFF, as stock rows hold. This is what an
// editor creating a NEW component instance starts from: a record is complete or it is not a record,
// and author_cr_table refuses one with a missing field rather than filling a hole with zeros behind
// the author's back.
std::vector<std::pair<FieldId, model::FieldValue>> default_record_fields(const CrEmitter&);
// The component_flags stock rows of a type hold, which default_record_fields seats; nullopt where stock holds 0.
std::optional<u32> stock_component_flags(std::string_view type_name) noexcept;
// A network id's lookup_flags (bit0 IsDependency) starts at 1, as on every stock CR15NetIdCR row outside a track point.
// Editors before 11-11 wrote 0 there for every new mover; on open this sets it on each actor without a CR15TrackPointCR
// (the only stock rows that hold 0) and returns how many rows it changed.
std::size_t repair_net_id_dependency(model::Document&);
// Test switch for the must-fail: off seats 0 in new rows and leaves a stored 0 in place.
void set_net_id_dependency_rule(bool on) noexcept;


// Whether this type's record holds an `NRadEngine::CMemBlock` — a payload the ENGINE itself does not
// interpret (`InspectMemBlock` copies `size` raw bytes) and which
// this codec therefore carries as bytes. It is the one and only leaf in any LOCKED layout that is
// not a typed field, so a harness can pin the SET of carriers rather than assert a bare zero.
bool record_has_opaque_leaf(const CrEmitter&) noexcept;

Result<CrTable>         decode_cr_table(const CrEmitter&, std::span<const u8>);
// No rows and default descriptor state: the table a level that never carried this type starts from.
Result<CrTable>         empty_cr_table(const CrEmitter&);
// A checkpoint table names one of its rows as the primary one, and that row carries a flag. When the named row is gone
// (or the table was made from scratch) this picks one. Tables of other types, or already naming a row, are unchanged.
void                    settle_primary_checkpoint(const CrEmitter&, CrTable&);
Result<std::vector<u8>> author_cr_table(const CrEmitter&, const CrTable&);
Result<CrTable>         table_meta_from_body(const CrEmitter&, const model::OpaqueBody&);
model::OpaqueBody       table_meta_to_body(const CrEmitter&, const CrTable&);

// A row field holding the u16 position of the row's own value in a pool the table carries:
// SBaseInstanceModelCD::SResource::Finalize deduplicates every row's value into a sorted pool and
// writes each row's position in it. The pool entry is
// the row's `key` fields; a row whose index is `unset` names no entry.
struct PooledIndex {
    std::size_t          pool{};   // which of the table's Independent slots, in layout order
    FieldId              index{};
    std::vector<FieldId> key;
    std::optional<u32>   unset;
};
using PoolEntry = std::vector<u64>;
using RowFields = std::vector<std::pair<FieldId, model::FieldValue>>;

// A field naming one transform of the actor's model (a sound's Follow transform, an effect's attach point). Unset is
// ~0 on every stock row and 0 never appears there: 0 names a transform no model has, so the component follows
// nothing and a sound posts but is never heard.
bool is_transform_reference(std::string_view type_name, std::string_view field) noexcept;
// The transform references `row` holds as 0, by record field name.
std::vector<std::string_view> zero_transform_references(const CrEmitter&, const RowFields& row);
// Editors before 11-09 wrote 0 for a transform reference's None. Since stock never holds 0 there, a stored 0 is that
// None: these rewrite it to ~0 and return how many fields they rewrote. Project open and export both run them.
std::size_t repair_zero_transform_references(const CrEmitter&, RowFields& row);
std::size_t repair_zero_transform_references(model::Document&);
// True for a 0 the repair would rewrite: anything comparing a document's fields with their imported state reads it as ~0.
bool reads_as_none_reference(const CrEmitter&, FieldId, const model::FieldValue&);
// Test switch for the repair's must-fail: off leaves a stored 0 in place.
void set_transform_reference_repair(bool on) noexcept;

std::vector<PooledIndex> pooled_indices(const CrEmitter&);

// Each pooled index's pool as `table` carries it, in `pooled_indices` order.
Result<std::vector<std::vector<PoolEntry>>> pool_entries(const CrEmitter&, const CrTable&);

// The engine's pool order: entries compared field by field as signed 64-bit values.
bool pool_less(const PoolEntry&, const PoolEntry&) noexcept;

// The table state for a table holding exactly `rows`: each pool becomes the distinct entries its
// rows name, in pool order, and each row's index is rewritten to its entry's position. A table
// with no pooled index comes back unchanged.
Result<model::OpaqueBody> repool(const CrEmitter&, const model::OpaqueBody& state, std::span<RowFields* const> rows);

// A row whose pooled index does not land on the row's own value: past the pool's end, or on another
// entry. The engine resolves the row through that index, so it draws another model or reads out of
// bounds (L1 E1: index 191 of an 81-entry pool faulted CStaticInstanceModelCS init).
struct MisplacedIndex {
    std::size_t   row{};
    ActorNameHash owner{};
    u32           index{};
    std::size_t   pool_size{};
    PoolEntry     own;
    PoolEntry     landed;   // empty when the index is past the pool's end
};
Result<std::vector<MisplacedIndex>> misplaced_pooled_indices(const CrEmitter&, const CrTable&);

// PERF_TABLES s3.9.3: the CR producers. Each returns native patches of the table's state body equal to
// what its legacy producer in persistence writes, or a fallback naming why the legacy one must run.
//
// capacity_patches for one system: `rows_now` is DocIndex::row_count, `rows_after` adds the entering
// rows. A slot sized for the rows grows to `rows_after`; one sized for their bitmap words grows to the
// new word count. With `repool_follows` (insert, where repool_patches runs next on the same table and
// rewrites every Independent slot to its pool's size), Independent slots are left to the repool.
ProducerResult capacity_edits(const CrEmitter&, const model::OpaqueBody* state, u64 rows_now, u64 rows_after,
                              bool repool_follows = false);

// Rows now holding `entry` in pool `pool` (PooledIndex::pool): DocIndex::pool_refs.
using PoolRefs = std::function<u32(std::size_t pool, const PoolEntry&)>;

// repool_patches for one system. When every entering key is already pooled and no leaving key drops to
// zero refs, the pools stay and each entering row's index is set to its key's place, as the legacy repool
// writes it; the only body edit is the legacy repool's dense capacity words, where a slot (a stock table)
// still reserves spare ones. Anything else falls back ("repool_key_set_changed" when the key
// set changes). Precondition the legacy repool does not need: the document's rows agree with the pools
// (each pooled entry referenced, each staying index on its key), which every repool leaves behind.
ProducerResult repool_fast(const CrEmitter&, const model::OpaqueBody* state, std::span<RowFields* const> entering,
                           std::span<const RowFields* const> leaving, const PoolRefs& refs);

}  // namespace echo::codecs
