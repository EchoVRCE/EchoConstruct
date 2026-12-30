#pragma once

#include <cstddef>
#include <optional>
#include <span>
#include <unordered_map>
#include <vector>

#include <echo/document-model/commands.hpp>
#include <echo/document-model/document.hpp>
#include <echo/document-model/slot_shift.hpp>

namespace echo::model {

struct SlotRef  { ActorId actor; u32 component; u32 slot; };
struct ReferrerField { ActorId actor; CsNameHash system; u32 component; FieldId field; };

// A pool entry of one pooled index: the row's `key` symbols, for the table's pool `pool`.
struct PoolKey {
    u32              pool{};
    std::vector<u64> entry;
    bool operator==(const PoolKey&) const = default;
};

// codecs::PooledIndex, restated: document-model links no codecs.
struct PooledIndexKeys {
    CsNameHash           system{};
    u32                  pool{};
    FieldId              index{};
    std::vector<FieldId> key;
    std::optional<u32>   unset;
};

// The registry facts the index reads components by. Persistence fills them from codecs.
struct DocIndexKeys {
    SlotKeys                     slots;
    CsNameHash                   si_system{};
    std::optional<FieldId>       si_asset;
    CsNameHash                   movable_system{};
    std::optional<FieldId>       movable_asset;
    FieldId                      copied_from{};
    std::vector<PooledIndexKeys> pooled;
};

// Queries answer for the document as of the last `sync`, except `position` and `by_nodeid`, which also see
// erases and inserts noted since. Queries repair lazily, so a DocIndex is not safe for concurrent readers.
class DocIndex {
public:
    using RowReader = std::vector<u64> (*)(const Document&);   // nodeids holding an SI instance row
    static DocIndex build(const Document&, RowReader);         // O(n): the cold path and the oracle
    static DocIndex build(const Document&, RowReader, const DocIndexKeys&);
    // maintenance (called by Bound)
    void mark_dirty(ActorId) noexcept;                         // ActorAdded, ComponentChanged, parent change
    void mark_removed(ActorId) noexcept;
    void mark_resource(ResourceId) noexcept;                   // ResourceChanged: re-read that one resource's kind/variant
    void note_actor_erased(std::size_t position) noexcept;     // later positions repaired lazily
    void note_actor_inserted(std::size_t position) noexcept;
    void note_rows(std::span<const RowNote>, bool forward) noexcept;
    void rows_stale() noexcept;                                // next row query re-reads via RowReader (counted)
    void apply_shift(const SlotShift&);                        // O(tail) slot rewrites; marks no actor dirty
    void sync(const Document&);                                // O(dirty x components)
    bool operator==(const DocIndex&) const;
    // actors and positions (Bound's by_id_/by_nodeid_ use these)
    std::optional<ActorId>     by_nodeid(ActorNameHash) const;   // first in document order, as ids_by_nodeid
    std::optional<std::size_t> position(ActorId) const;
    std::span<const ActorId>   children(std::optional<ActorId> parent) const;
    bool                       name_taken(u64 name_hash) const;
    // slots
    u32 row_count(CsNameHash system) const;   // EXACTLY capacity_patches' `current`: row_slot, no extras filter (edit_ops.cpp:544-549)
    u32 next_row(CsNameHash system) const;    // max slot + 1 (edit_ops.cpp:1077-1088)
    u32 next_actor_slot() const;
    std::span<const SlotRef> slots_from(CsNameHash system, u32 first) const;   // ordered by slot
    std::span<const SlotRef> actor_slots_from(u32 first) const;
    // pools and references
    u32 pool_refs(CsNameHash system, const PoolKey&) const;
    std::span<const ReferrerField> referrers(u64 symbol) const;  // top-level Symbol64 and plain u64 fields: scripts name objects by number
    // placements (B2)
    std::optional<u64> si_model(ActorId) const;       // first SI component's `asset` Symbol64 (level_table_patches.cpp:103-110)
    std::optional<u64> copied_from(ActorId) const;    // first copied_from_field u64 in any component (:148-153)
    u32  si_placements(u64 model) const;              // actors with si_model == model
    u32  movable_placements(u64 model) const;         // CInstanceModelCRWin10 `asset` refs over EVERY actor (:117-123)
    bool has_si_row(u64 nodeid) const;
    std::span<const ActorId> rowless_si_placements(u64 model) const;   // si_model == model && !has_si_row; unordered
    bool is_mesh_body(u64 resource_name) const;       // the Resource holds a MeshBody (:99-101)

private:
    static constexpr u32 kNone = 0xFFFFFFFFu;

    struct SlotEntry { CsNameHash system; bool actor_slot; u32 component; u32 slot; };
    struct PoolMapKey {
        u64     system{};
        PoolKey key;
        bool operator==(const PoolMapKey&) const = default;
    };
    struct PoolMapHash { std::size_t operator()(const PoolMapKey&) const noexcept; };
    struct RefEntry { u64 symbol; u32 at; };   // `at` indexes referrers_[symbol]
    struct ActorEntry {
        bool                   indexed{};
        ActorNameHash          nodeid{};
        std::optional<u64>     name_hash;
        std::optional<ActorId> parent;
        std::optional<u64>     si_model;
        std::optional<u64>     copied_from;
        mutable u32            rowless_at{kNone};   // index in rowless_[*si_model]
        std::vector<SlotEntry>  slots;
        std::vector<PoolMapKey> pools;
        std::vector<RefEntry>   refs;
        std::vector<u64>        movable;
    };
    struct ResourceEntry { u64 name; bool mesh; std::size_t hint; };

    void index_actor(const Actor&, bool bulk);
    void unindex_actor(u32 id);
    void insert_by_position(std::vector<ActorId>& list, ActorId id, bool bulk) const;
    void remove_ref(const RefEntry&);
    void add_rowless(u32 id, const ActorEntry&) const;
    void remove_rowless(const ActorEntry&) const;
    void sync_resource(ResourceId);
    void index_resource(const Resource&, std::size_t at);
    void repair_positions() const;
    void refresh_rows() const;
    void load_rows() const;
    bool row_held(u64 nodeid) const;
    const Actor* live_actor(u32 id) const;
    const ActorEntry* entry(ActorId) const;

    const Document* doc_{};
    RowReader       reader_{};
    DocIndexKeys    keys_;
    std::unordered_map<u64, std::vector<std::size_t>> pooled_by_system_;   // into keys_.pooled

    std::vector<ActorEntry> entries_;   // by ActorId: Bound allocates ids densely from 1
    mutable std::vector<u32> pos_;      // by ActorId; valid below first_stale_ and checked against the document
    mutable std::size_t      first_stale_{0};
    std::vector<ActorId>     dirty_;
    std::vector<ResourceId>  dirty_resources_;

    std::unordered_map<u64, u32>                  taken_;
    std::unordered_map<u64, std::vector<ActorId>> by_nodeid_;   // each in document order
    std::unordered_map<u64, std::vector<ActorId>> children_;    // by parent id, roots under kRoot; document order
    std::unordered_map<u64, std::vector<SlotRef>> row_slots_;   // by system, actor slots excluded; by slot
    std::vector<SlotRef>                          actor_slots_;
    std::unordered_map<u64, u32>                  row_count_;
    std::unordered_map<PoolMapKey, u32, PoolMapHash> pools_;
    std::unordered_map<u64, std::vector<ReferrerField>> referrers_;  // unordered within a symbol
    std::unordered_map<u64, u32>                  si_count_;
    std::unordered_map<u64, u32>                  movable_count_;
    std::unordered_map<u32, ResourceEntry>        resources_;
    std::unordered_map<u64, u32>                  mesh_names_;

    mutable bool                                          rows_stale_{true};
    mutable std::unordered_map<u64, u32>                  rows_;      // nodeid -> instance rows naming it
    mutable std::unordered_map<u64, std::vector<ActorId>> rowless_;   // by model; unordered
};

// Persistence registers these once; `index_of`'s fresh builds and `build(doc, reader)` use the keys.
void register_doc_index_schema(DocIndexKeys, DocIndex::RowReader);
DocIndexKeys        doc_index_keys();
DocIndex::RowReader doc_index_row_reader() noexcept;
// Bound binds its live index here (null unbinds); `index_of` returns it while bound.
void set_live_index(const Document&, const DocIndex*);

// The bound stack's live index, else a fresh build (counted). A fresh build stays valid for the next 7 fresh
// builds on this thread.
const DocIndex& index_of(const Document&);

}  // namespace echo::model
