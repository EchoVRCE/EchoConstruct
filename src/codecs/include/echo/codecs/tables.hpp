#pragma once

// The decoded form of the level tables. These types name nothing from the spec registry, so a layer
// that may depend on `codecs` but not on `spec-registry` — the assembler — can hold them.

#include <span>
#include <unordered_set>
#include <utility>
#include <vector>

#include <echo_contracts.hpp>
#include <echo/codecs/table_edits.hpp>

namespace echo::codecs {

// ── CR component tables ─────────────────────────────────────────────────────────────────────────
struct ComponentRecord {
    ActorNameHash owner{};          // SLookup.actornodeid
    Symbol64      instance_name{};  // SLookup.name — unique per actor (SR-G2-UNIQUENAME)
    u32           slot{};           // ordinal position in the table; the slot==index law
    bool          bitmap_bit{false};
    // The record's fixed fields, then — for a type whose record holds nested CTables — that
    // record's VARIABLE-LENGTH TAIL, flattened into the same list under ids from
    // `registry::kFieldNestedBase` (registry.hpp states the walk order). Keeping the tail here
    // rather than in side state is what makes it move, undo and delete with the component.
    std::vector<std::pair<FieldId, model::FieldValue>> fields;
};

// The descriptor state LAW D1 makes real: `capacity` is not `records.size()`, and recomputing it
// silently changes `size` and corrupts the file. `grow_chunk`, `alignment` and `flags` are carried
// for the same reason — a byte we do not model is a byte we cannot re-author.
struct TableSlotMeta {
    u64 capacity{};
    u64 grow_chunk{};
    u32 alignment{};
    u32 flags{1};
};

struct CrTable {
    std::vector<TableSlotMeta>   slots;    // one per layout slot, in header order — EVERY role
    TableSlotMeta                bitmap;   // bitmap 0's descriptor state, where the type has one
    std::vector<ComponentRecord> records;
    // The table's own state, which belongs to no single record: the fixed header's non-derived
    // scalars (CCheckpointCRWin10's `primarycheckpoint`), and the rows of any slot whose row count
    // is NOT the record count (CInstanceModelCRWin10's `instancenames`), flattened the same way a
    // record's tail is.
    std::vector<u64>                                   scalars;
    std::vector<std::pair<FieldId, model::FieldValue>> table_state;
};

// ── CActorDataResource — the actor table (149,192 B on mpl_arena_a) ─────────────────────────────
struct ActorRow {
    Symbol64 nodeid{};      // rad_hash(actor name); the actor's identity. No sentinel: 1459/1459
    Symbol64 name{};        // a second, sparse name symbol; unset on most actors
    Symbol64 prefabid{};    // unset when the actor belongs to no prefab
    u32      numpooled{};   // u16 on disk
    u32      parent{};      // u16 actor INDEX on disk, 0xFFFF = root
    Quat     rot;
    Vec3     pos;
    Vec3     scale;
    u32      xf_pad0{};
    u32      xf_pad1{};
    bool     bits[5]{};     // five parallel bitfields; bits0 is the dynamic-prop marker
};

// An extra key-array entry whose nodeid is not any actor's own — the engine's actor-name aliases.
struct ActorAlias {
    Symbol64 alias{};
    Symbol64 target{};      // the nodeid of the actor it resolves to; the INDEX is derived
};

struct ActorTable {
    std::vector<ActorRow>      rows;
    std::vector<ActorAlias>    aliases;
    std::vector<TableSlotMeta> header_slots;   // 13, in header order
    TableSlotMeta              group_template; // every prefab group's inline descriptor
    u64                        scalar56{};
    u64                        scalar120{};
};

Result<ActorTable>      decode_actor_table(std::span<const u8>);
Result<std::vector<u8>> author_actor_table(const ActorTable&);
// Raises each header slot's capacity to what `actors` rows (plus the table's aliases) need, by the
// rule author_actor_table applies: capacity = max(carried, count). The prefab-group slot is left
// alone because adding an actor adds no group. True when any capacity grew.
bool grow_actor_table_capacity(ActorTable&, u64 actors);

// ── CComponentSpaceResource — the level's declared component systems ────────────────────────────
// +0 is the level's own identity, so it is written by PackageBuilder rather than modelled, and each
// entry's `resourcename` is the same identity. What the model holds is the SET of systems; the
// order (signed-ascending by system key, a binary-search table) is derived.
struct ComponentSpace {
    std::vector<Symbol64> systems;
    TableSlotMeta         meta;
};

Result<ComponentSpace> decode_component_space(std::span<const u8>);
// `identity_slots` receives the byte offset of every field the level identity determines, so the
// caller declares them to PackageBuilder instead of remembering to.
Result<std::vector<u8>> author_component_space(const ComponentSpace&, std::vector<u32>& identity_slots);

// ── Where a table's non-record state lives in the Document ──────────────────────────────────────
//
// A table carries state that is not a per-record field: LAW D1's `capacity`, the grow chunk, the
// alignment request, the two unattributed scalars in the actor table's header. It is real editable
// model state — recomputing it changes the emitted `size` and corrupts the file — so it rides in an
// Opaque resource named after the type. The MAPPING between that resource's fields and the table is
// stated HERE, once: the importer writes it, the assembler reads it, and a from-scratch authoring
// path builds it, and none of the three may invent its own field numbering.
inline constexpr u64 kUnsetSymbol = 0xFFFFFFFFFFFFFFFFull;

model::OpaqueBody  actor_table_state_body(const ActorTable&, SpecId layout);
Result<ActorTable> actor_table_state_from_body(const model::OpaqueBody&);   // metadata only, no rows

// PERF_TABLES s3.9.3, the actor table's state. Native patches equal to what persistence's legacy
// producers write, or a fallback ("actor_state_noncanonical" when the body is not in the exact form
// actor_table_state_body writes, which the legacy decode and re-encode would normalise).
//
// actor_capacity_patch: each header slot grows to what `actors_after` actors need (grow_actor_table_capacity).
ProducerResult actor_capacity_edit(const model::OpaqueBody* state, u64 actors_after);
// alias_repair and add_aliases in one: aliases whose target is leaving go, then `adding` (alias, target)
// pairs are appended unless already held. An alias held for another target falls back ("alias_taken"),
// where add_aliases refuses.
ProducerResult alias_edits(const model::OpaqueBody* state, std::span<const std::pair<u64, u64>> adding,
                           const std::unordered_set<u64>& leaving);

model::OpaqueBody      component_space_state_body(const ComponentSpace&, SpecId layout);
Result<ComponentSpace> component_space_state_from_body(const model::OpaqueBody&);

// The per-actor columns of CActorDataResource that the frozen model::Actor cannot hold. They ride
// on a synthetic component instance keyed by the resource type that owns them, so the component
// space's derivation excludes them by DATA (the type has no CR layout) rather than by a special
// case. (Design defect D-17, WAVE1_REPORT.md §Defects.)
enum class ActorExtra { NameSymbol, PrefabId, NumPooled, XfPad0, XfPad1, Bit0, Bit1, Bit2, Bit3, Bit4 };

FieldId    actor_extra_field(ActorExtra) noexcept;
Symbol64   actor_extras_instance_name() noexcept;
CsNameHash actor_extras_system() noexcept;

// ── CGameLevelInfoResource — 16 bytes: the parent identity, then an unset symbol ────────────────
inline constexpr u32 kLevelInfoSize = 16;
inline constexpr u32 kLevelInfoParentOffset = 0;
std::vector<u8>  author_level_info();
Result<Symbol64> decode_level_info_parent(std::span<const u8>);

}  // namespace echo::codecs
