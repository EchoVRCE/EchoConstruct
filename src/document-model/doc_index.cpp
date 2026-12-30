#include <echo/document-model/doc_index.hpp>

#include <algorithm>
#include <deque>
#include <limits>
#include <mutex>
#include <tuple>

#include <echo/foundation/work_counters.hpp>

namespace echo::model {
namespace {

constexpr u64         kRoot  = ~0ull;
constexpr std::size_t kClean = std::numeric_limits<std::size_t>::max();

u32 raw(ActorId id) { return static_cast<u32>(id); }
u64 raw(ActorNameHash h) { return static_cast<u64>(h); }
u64 raw(CsNameHash h) { return static_cast<u64>(h); }

u64 parent_key(const std::optional<ActorId>& parent) { return parent ? static_cast<u64>(raw(*parent)) : kRoot; }

const FieldValue* field_of(const ComponentInstance& comp, FieldId field) {
    for (const auto& [id, value] : comp.fields)
        if (id == field) return &value;
    return nullptr;
}

std::optional<u32> u32_of(const ComponentInstance& comp, FieldId field) {
    const FieldValue* value = field_of(comp, field);
    const u32*        v     = value != nullptr ? std::get_if<u32>(&value->v) : nullptr;
    return v != nullptr ? std::optional<u32>(*v) : std::nullopt;
}

// The entry codecs::repool pools this row under; none when its index is unset or the row is one repool refuses.
std::optional<PoolKey> pool_key_of(const ComponentInstance& comp, const PooledIndexKeys& p) {
    const std::optional<u32> at = u32_of(comp, p.index);
    if (!at || (p.unset && *at == *p.unset)) return std::nullopt;
    PoolKey key{p.pool, {}};
    for (const FieldId id : p.key) {
        const FieldValue* v   = field_of(comp, id);
        const auto*       sym = v != nullptr ? std::get_if<Symbol64>(&v->v) : nullptr;
        if (sym == nullptr) return std::nullopt;
        key.entry.push_back(static_cast<u64>(*sym));
    }
    return key;
}

template <class Map, class Key>
void decrement(Map& map, const Key& key) {
    const auto it = map.find(key);
    if (it != map.end() && --it->second == 0) map.erase(it);
}

void erase_id(std::unordered_map<u64, std::vector<ActorId>>& lists, u64 key, ActorId id) {
    const auto it = lists.find(key);
    if (it == lists.end()) return;
    std::vector<ActorId>& list = it->second;
    if (const auto at = std::find(list.begin(), list.end(), id); at != list.end()) list.erase(at);
    if (list.empty()) lists.erase(it);
}

bool slot_less(const SlotRef& a, const SlotRef& b) { return a.slot < b.slot; }

void insert_slot(std::vector<SlotRef>& list, SlotRef ref, bool bulk) {
    if (bulk) {
        list.push_back(ref);
        return;
    }
    list.insert(std::upper_bound(list.begin(), list.end(), ref, slot_less), ref);
}

void erase_slot(std::vector<SlotRef>& list, ActorId actor, u32 component, u32 slot) {
    const auto [lo, hi] = std::equal_range(list.begin(), list.end(), SlotRef{actor, component, slot}, slot_less);
    const auto at = std::find_if(lo, hi, [&](const SlotRef& r) { return r.actor == actor && r.component == component; });
    if (at != hi) list.erase(at);
}

auto slot_tuple(const SlotRef& r) { return std::tuple(r.slot, raw(r.actor), r.component); }
auto field_tuple(const ReferrerField& r) { return std::tuple(raw(r.actor), raw(r.system), r.component, static_cast<u32>(r.field)); }

// Ties in slot order depend on edit history, so equality compares each list in a total order.
bool same_slots(std::vector<SlotRef> a, std::vector<SlotRef> b) {
    const auto less = [](const SlotRef& x, const SlotRef& y) { return slot_tuple(x) < slot_tuple(y); };
    std::sort(a.begin(), a.end(), less);
    std::sort(b.begin(), b.end(), less);
    return std::equal(a.begin(), a.end(), b.begin(), b.end(), [](const SlotRef& x, const SlotRef& y) { return slot_tuple(x) == slot_tuple(y); });
}

bool same_fields(std::vector<ReferrerField> a, std::vector<ReferrerField> b) {
    const auto less = [](const ReferrerField& x, const ReferrerField& y) { return field_tuple(x) < field_tuple(y); };
    std::sort(a.begin(), a.end(), less);
    std::sort(b.begin(), b.end(), less);
    return std::equal(a.begin(), a.end(), b.begin(), b.end(), [](const ReferrerField& x, const ReferrerField& y) { return field_tuple(x) == field_tuple(y); });
}

template <class T>
bool same_unordered(std::vector<T> a, std::vector<T> b) {
    std::sort(a.begin(), a.end());
    std::sort(b.begin(), b.end());
    return a == b;
}

template <class Map, class Same>
bool same_lists(const Map& a, const Map& b, Same same) {
    if (a.size() != b.size()) return false;
    for (const auto& [key, list] : a) {
        const auto other = b.find(key);
        if (other == b.end() || !same(list, other->second)) return false;
    }
    return true;
}

u64 mix(u64 x) {
    x ^= x >> 30;
    x *= 0xBF58476D1CE4E5B9ull;
    x ^= x >> 27;
    x *= 0x94D049BB133111EBull;
    return x ^ (x >> 31);
}

struct Registry {
    std::mutex                                           mutex;
    DocIndexKeys                                         keys;
    DocIndex::RowReader                                  reader{};
    std::unordered_map<const Document*, const DocIndex*> live;
};

Registry& registry() {
    static Registry& r = *new Registry;   // never destroyed: documents held by globals unregister during static teardown
    return r;
}

}  // namespace

std::size_t DocIndex::PoolMapHash::operator()(const PoolMapKey& k) const noexcept {
    u64 h = mix(k.system);
    h     = mix(h ^ k.key.pool);
    for (const u64 v : k.key.entry) h = mix(h ^ v);
    return static_cast<std::size_t>(h);
}

DocIndex DocIndex::build(const Document& doc, RowReader reader) { return build(doc, reader, doc_index_keys()); }

DocIndex DocIndex::build(const Document& doc, RowReader reader, const DocIndexKeys& keys) {
    perf::WorkCounters& counters = perf::counters();
    ++counters.index_rebuilds;
    counters.actors_scanned += doc.actors.size();
    counters.resources_scanned += doc.resources.size();
    DocIndex ix;
    ix.doc_    = &doc;
    ix.reader_ = reader;
    ix.keys_   = keys;
    for (std::size_t k = 0; k < keys.pooled.size(); ++k) ix.pooled_by_system_[raw(keys.pooled[k].system)].push_back(k);
    ix.load_rows();

    u32 max_id = 0;
    for (const Actor& a : doc.actors) max_id = std::max(max_id, raw(a.id));
    ix.entries_.resize(static_cast<std::size_t>(max_id) + 1);
    ix.pos_.assign(static_cast<std::size_t>(max_id) + 1, kNone);
    for (std::size_t i = 0; i < doc.actors.size(); ++i) ix.pos_[raw(doc.actors[i].id)] = static_cast<u32>(i);
    ix.first_stale_ = kClean;
    for (const Actor& a : doc.actors) ix.index_actor(a, true);
    for (auto& [system, list] : ix.row_slots_) std::stable_sort(list.begin(), list.end(), slot_less);
    std::stable_sort(ix.actor_slots_.begin(), ix.actor_slots_.end(), slot_less);
    for (std::size_t i = 0; i < doc.resources.size(); ++i) ix.index_resource(doc.resources[i], i);
    return ix;
}

void DocIndex::mark_dirty(ActorId id) noexcept { dirty_.push_back(id); }

void DocIndex::mark_removed(ActorId id) noexcept { dirty_.push_back(id); }

void DocIndex::mark_resource(ResourceId id) noexcept { dirty_resources_.push_back(id); }

void DocIndex::note_actor_erased(std::size_t position) noexcept {
    if (!perf::mutant("doc_index_no_position_repair")) first_stale_ = std::min(first_stale_, position);
}

void DocIndex::note_actor_inserted(std::size_t position) noexcept {
    if (!perf::mutant("doc_index_no_position_repair")) first_stale_ = std::min(first_stale_, position);
}

void DocIndex::note_rows(std::span<const RowNote> notes, bool forward) noexcept {
    if (rows_stale_ || perf::mutant("doc_index_drop_row_notes")) return;   // the re-read will see these rows
    for (const RowNote& note : notes) {
        const bool added = note.added == forward;
        if (added) {
            if (++rows_[note.nodeid] != 1) continue;
        } else {
            const auto held = rows_.find(note.nodeid);
            if (held == rows_.end() || --held->second != 0) continue;
            rows_.erase(held);
        }
        const auto holders = by_nodeid_.find(note.nodeid);
        if (holders == by_nodeid_.end()) continue;
        for (const ActorId id : holders->second) {
            const ActorEntry& e = entries_[raw(id)];
            if (!e.si_model) continue;
            if (added && e.rowless_at != kNone) remove_rowless(e);
            if (!added && e.rowless_at == kNone) add_rowless(raw(id), e);
        }
    }
}

void DocIndex::rows_stale() noexcept { rows_stale_ = true; }

void DocIndex::apply_shift(const SlotShift& shift) {
    if (shift.moved.empty()) return;
    std::vector<SlotRef>* list = &actor_slots_;
    if (!shift.actor_slot) {
        const auto it = row_slots_.find(raw(shift.system));
        if (it == row_slots_.end()) return;
        list = &it->second;
    }
    const bool  keep_entries = !perf::mutant("doc_index_shift_skips_entries");
    const auto  first        = std::lower_bound(list->begin(), list->end(), SlotRef{ActorId{}, 0, shift.first_affected}, slot_less);
    std::size_t below        = 0;   // moved slots at or below the current one; the tail is sorted, so it only grows
    for (auto ref = first; ref != list->end(); ++ref) {
        u32 next = ref->slot;
        if (shift.up) {
            while (below < shift.moved.size() && shift.moved[below] <= ref->slot + below) ++below;
            next = ref->slot + static_cast<u32>(below);
        } else {
            while (below < shift.moved.size() && shift.moved[below] < ref->slot) ++below;
            next = ref->slot - static_cast<u32>(below);
        }
        if (next == ref->slot) continue;
        if (keep_entries) {
            for (SlotEntry& s : entries_[raw(ref->actor)].slots) {
                if (s.component == ref->component && s.actor_slot == shift.actor_slot && s.slot == ref->slot) {
                    s.slot = next;
                    break;
                }
            }
        }
        ref->slot = next;
    }
}

void DocIndex::sync(const Document& doc) {
    doc_ = &doc;
    if (perf::mutant("doc_index_skip_dirty")) {
        dirty_.clear();
        dirty_resources_.clear();
        return;
    }
    repair_positions();
    std::sort(dirty_.begin(), dirty_.end());
    dirty_.erase(std::unique(dirty_.begin(), dirty_.end()), dirty_.end());
    // Every stale contribution leaves first, so the ordered lists hold only live actors when the new ones go in.
    for (const ActorId id : dirty_)
        if (raw(id) < entries_.size() && entries_[raw(id)].indexed) unindex_actor(raw(id));
    for (const ActorId id : dirty_)
        if (const Actor* a = live_actor(raw(id))) index_actor(*a, false);
    dirty_.clear();

    std::sort(dirty_resources_.begin(), dirty_resources_.end());
    dirty_resources_.erase(std::unique(dirty_resources_.begin(), dirty_resources_.end()), dirty_resources_.end());
    for (const ResourceId id : dirty_resources_) sync_resource(id);
    dirty_resources_.clear();
}

void DocIndex::index_actor(const Actor& a, bool bulk) {
    const u32 id = raw(a.id);
    if (entries_.size() <= id) entries_.resize(static_cast<std::size_t>(id) + 1);
    if (entries_[id].indexed) unindex_actor(id);
    ActorEntry& e = entries_[id];
    e             = ActorEntry{};
    e.indexed     = true;
    e.nodeid      = a.nodeid;
    e.parent      = a.parent;
    ++taken_[raw(a.nodeid)];
    if (!a.name.empty()) {
        e.name_hash = static_cast<u64>(rad_hash(a.name));
        ++taken_[*e.name_hash];
    }
    insert_by_position(by_nodeid_[raw(a.nodeid)], a.id, bulk);
    insert_by_position(children_[parent_key(a.parent)], a.id, bulk);

    perf::counters().components_scanned += a.components.size();
    for (u32 c = 0; c < a.components.size(); ++c) {
        const ComponentInstance& comp = a.components[c];
        if (const std::optional<u32> slot = u32_of(comp, keys_.slots.slot_field)) {
            ++row_count_[raw(comp.system)];
            const bool actor_slot = comp.system == keys_.slots.actor_system && comp.instance_name == keys_.slots.actor_instance;
            e.slots.push_back({comp.system, actor_slot, c, *slot});
            insert_slot(actor_slot ? actor_slots_ : row_slots_[raw(comp.system)], {a.id, c, *slot}, bulk);
        }
        if (const auto pooled = pooled_by_system_.find(raw(comp.system)); pooled != pooled_by_system_.end()) {
            for (const std::size_t k : pooled->second) {
                std::optional<PoolKey> key = pool_key_of(comp, keys_.pooled[k]);
                if (!key) continue;
                PoolMapKey mapped{raw(comp.system), std::move(*key)};
                ++pools_[mapped];
                e.pools.push_back(std::move(mapped));
            }
        }
        for (const auto& [field, value] : comp.fields) {
            const auto* sym = std::get_if<Symbol64>(&value.v);
            const auto* number = std::get_if<u64>(&value.v);
            if (sym == nullptr && number == nullptr) continue;
            const u64              symbol = sym != nullptr ? static_cast<u64>(*sym) : *number;
            std::vector<ReferrerField>& refs   = referrers_[symbol];
            e.refs.push_back({symbol, static_cast<u32>(refs.size())});
            refs.push_back({a.id, comp.system, c, field});
            if (sym == nullptr) {
                if (field == keys_.copied_from && !e.copied_from) e.copied_from = symbol;
                continue;
            }
            if (!e.si_model && comp.system == keys_.si_system && keys_.si_asset && field == *keys_.si_asset) e.si_model = symbol;
            if (comp.system == keys_.movable_system && keys_.movable_asset && field == *keys_.movable_asset) {
                e.movable.push_back(symbol);
                ++movable_count_[symbol];
            }
        }
    }
    if (e.si_model) {
        ++si_count_[*e.si_model];
        if (!rows_stale_ && !row_held(raw(a.nodeid))) add_rowless(id, e);
    }
}

void DocIndex::unindex_actor(u32 id) {
    ActorEntry&   e   = entries_[id];
    const ActorId aid = static_cast<ActorId>(id);
    decrement(taken_, raw(e.nodeid));
    if (e.name_hash) decrement(taken_, *e.name_hash);
    erase_id(by_nodeid_, raw(e.nodeid), aid);
    erase_id(children_, parent_key(e.parent), aid);
    for (const SlotEntry& s : e.slots) {
        decrement(row_count_, raw(s.system));
        if (s.actor_slot) {
            erase_slot(actor_slots_, aid, s.component, s.slot);
        } else if (const auto it = row_slots_.find(raw(s.system)); it != row_slots_.end()) {
            erase_slot(it->second, aid, s.component, s.slot);
            if (it->second.empty()) row_slots_.erase(it);
        }
    }
    for (const PoolMapKey& key : e.pools) decrement(pools_, key);
    // remove_ref may re-point a later ref of this same actor, so each is read when its turn comes; a removed
    // one is retired, or its stale `at` could equal a later list end and take that re-point from its owner
    const bool retire = !perf::mutant("doc_index_keep_removed_refs");
    for (RefEntry& ref : e.refs) {
        remove_ref(ref);
        if (retire) ref.at = kNone;
    }
    for (const u64 model : e.movable) decrement(movable_count_, model);
    if (e.si_model) {
        decrement(si_count_, *e.si_model);
        if (!rows_stale_ && e.rowless_at != kNone) remove_rowless(e);
    }
    e = ActorEntry{};
}

void DocIndex::insert_by_position(std::vector<ActorId>& list, ActorId id, bool bulk) const {
    if (bulk) {
        list.push_back(id);
        return;
    }
    const u32 at = pos_[raw(id)];
    list.insert(std::lower_bound(list.begin(), list.end(), at, [&](ActorId x, u32 p) { return pos_[raw(x)] < p; }), id);
}

void DocIndex::remove_ref(const RefEntry& ref) {
    const auto it = referrers_.find(ref.symbol);
    if (it == referrers_.end() || ref.at >= it->second.size()) return;
    std::vector<ReferrerField>& list = it->second;
    const u32              last = static_cast<u32>(list.size() - 1);
    if (ref.at != last) {
        list[ref.at] = list[last];
        for (RefEntry& owner : entries_[raw(list[ref.at].actor)].refs) {
            if (owner.symbol == ref.symbol && owner.at == last) {
                owner.at = ref.at;
                break;
            }
        }
    }
    list.pop_back();
    if (list.empty()) referrers_.erase(it);
}

void DocIndex::add_rowless(u32 id, const ActorEntry& e) const {
    std::vector<ActorId>& list = rowless_[*e.si_model];
    e.rowless_at               = static_cast<u32>(list.size());
    list.push_back(static_cast<ActorId>(id));
}

void DocIndex::remove_rowless(const ActorEntry& e) const {
    const auto it = rowless_.find(*e.si_model);
    if (it == rowless_.end() || e.rowless_at >= it->second.size()) return;
    std::vector<ActorId>& list = it->second;
    const u32             last = static_cast<u32>(list.size() - 1);
    if (e.rowless_at != last) {
        list[e.rowless_at]                      = list[last];
        entries_[raw(list[last])].rowless_at = e.rowless_at;
    }
    list.pop_back();
    if (list.empty()) rowless_.erase(it);
    e.rowless_at = kNone;
}

void DocIndex::sync_resource(ResourceId id) {
    std::size_t hint = 0;
    if (const auto it = resources_.find(static_cast<u32>(id)); it != resources_.end()) {
        hint = it->second.hint;
        if (it->second.mesh) decrement(mesh_names_, it->second.name);
        resources_.erase(it);
    }
    const std::vector<Resource>& resources = doc_->resources;
    std::size_t                  at        = hint;
    if (at >= resources.size() || resources[at].id != id) {
        // Resource inserts move later resources; resources do not grow with the level's actors.
        perf::counters().resources_scanned += resources.size();
        at = static_cast<std::size_t>(std::find_if(resources.begin(), resources.end(), [&](const Resource& r) { return r.id == id; }) - resources.begin());
    }
    if (at < resources.size()) index_resource(resources[at], at);
}

void DocIndex::index_resource(const Resource& r, std::size_t at) {
    const bool mesh = std::holds_alternative<MeshBody>(r.body);
    resources_[static_cast<u32>(r.id)] = {static_cast<u64>(r.name), mesh, at};
    if (mesh) ++mesh_names_[static_cast<u64>(r.name)];
}

void DocIndex::repair_positions() const {
    if (doc_ == nullptr || first_stale_ == kClean) return;
    const std::vector<Actor>& actors = doc_->actors;
    for (std::size_t i = first_stale_; i < actors.size(); ++i) {
        const u32 id = raw(actors[i].id);
        if (pos_.size() <= id) pos_.resize(static_cast<std::size_t>(id) + 1, kNone);
        pos_[id] = static_cast<u32>(i);
    }
    if (first_stale_ < actors.size()) perf::counters().positions_repaired += actors.size() - first_stale_;
    first_stale_ = kClean;
}

void DocIndex::load_rows() const {
    rows_.clear();
    if (reader_ != nullptr && doc_ != nullptr)
        for (const u64 nodeid : reader_(*doc_)) ++rows_[nodeid];
    rows_stale_ = false;
}

void DocIndex::refresh_rows() const {
    if (!rows_stale_) return;
    ++perf::counters().index_rebuilds;
    load_rows();
    rowless_.clear();
    for (u32 id = 0; id < entries_.size(); ++id) {
        const ActorEntry& e = entries_[id];
        e.rowless_at        = kNone;
        if (e.indexed && e.si_model && !row_held(raw(e.nodeid))) add_rowless(id, e);
    }
}

bool DocIndex::row_held(u64 nodeid) const { return rows_.contains(nodeid); }

const Actor* DocIndex::live_actor(u32 id) const {
    if (doc_ == nullptr || id >= pos_.size()) return nullptr;
    const u32 at = pos_[id];
    if (at == kNone || at >= doc_->actors.size() || raw(doc_->actors[at].id) != id) return nullptr;
    return &doc_->actors[at];
}

const DocIndex::ActorEntry* DocIndex::entry(ActorId id) const {
    return raw(id) < entries_.size() && entries_[raw(id)].indexed ? &entries_[raw(id)] : nullptr;
}

bool DocIndex::operator==(const DocIndex& o) const {
    repair_positions();
    o.repair_positions();
    refresh_rows();
    o.refresh_rows();
    const std::size_t n = std::max(entries_.size(), o.entries_.size());
    for (std::size_t id = 0; id < n; ++id) {
        const ActorEntry* a = entry(static_cast<ActorId>(id));
        const ActorEntry* b = o.entry(static_cast<ActorId>(id));
        if ((a == nullptr) != (b == nullptr)) return false;
        if (a == nullptr) continue;
        if (a->nodeid != b->nodeid || a->name_hash != b->name_hash || a->parent != b->parent || a->si_model != b->si_model
            || a->copied_from != b->copied_from || pos_[id] != o.pos_[id]) {
            return false;
        }
        const auto slot_key = [](const SlotEntry& s) { return std::tuple(raw(s.system), s.actor_slot, s.component, s.slot); };
        std::vector<std::tuple<u64, bool, u32, u32>> sa, sb;
        for (const SlotEntry& s : a->slots) sa.push_back(slot_key(s));
        for (const SlotEntry& s : b->slots) sb.push_back(slot_key(s));
        if (!same_unordered(std::move(sa), std::move(sb)) || !same_unordered(a->movable, b->movable)) return false;
        if (!std::is_permutation(a->pools.begin(), a->pools.end(), b->pools.begin(), b->pools.end())) return false;
        const auto ref_keys = [](const DocIndex& ix, const ActorEntry& e) {
            std::vector<std::tuple<u64, u32, u64, u32, u32>> keys;
            for (const RefEntry& r : e.refs) {
                const auto list = ix.referrers_.find(r.symbol);
                if (list == ix.referrers_.end() || r.at >= list->second.size()) {
                    keys.emplace_back(r.symbol, kNone, ~0ull, kNone, kNone);   // a dangling ref never matches a built one
                    continue;
                }
                const ReferrerField& f = list->second[r.at];
                keys.emplace_back(r.symbol, raw(f.actor), raw(f.system), f.component, static_cast<u32>(f.field));
            }
            return keys;
        };
        if (!same_unordered(ref_keys(*this, *a), ref_keys(o, *b))) return false;
    }
    if (taken_ != o.taken_ || by_nodeid_ != o.by_nodeid_ || children_ != o.children_ || row_count_ != o.row_count_
        || pools_ != o.pools_ || si_count_ != o.si_count_ || movable_count_ != o.movable_count_ || rows_ != o.rows_
        || mesh_names_ != o.mesh_names_) {
        return false;
    }
    return same_slots(actor_slots_, o.actor_slots_) && same_lists(row_slots_, o.row_slots_, same_slots)
        && same_lists(referrers_, o.referrers_, same_fields)
        && same_lists(rowless_, o.rowless_, [](const std::vector<ActorId>& x, const std::vector<ActorId>& y) { return same_unordered(x, y); });
}

std::optional<ActorId> DocIndex::by_nodeid(ActorNameHash nodeid) const {
    const auto it = by_nodeid_.find(raw(nodeid));
    if (it == by_nodeid_.end()) return std::nullopt;
    repair_positions();
    for (const ActorId id : it->second)
        if (live_actor(raw(id)) != nullptr) return id;
    return std::nullopt;
}

std::optional<std::size_t> DocIndex::position(ActorId id) const {
    repair_positions();
    if (live_actor(raw(id)) == nullptr) return std::nullopt;
    return pos_[raw(id)];
}

std::span<const ActorId> DocIndex::children(std::optional<ActorId> parent) const {
    const auto it = children_.find(parent_key(parent));
    return it != children_.end() ? std::span<const ActorId>(it->second) : std::span<const ActorId>();
}

bool DocIndex::name_taken(u64 name_hash) const { return taken_.contains(name_hash); }

u32 DocIndex::row_count(CsNameHash system) const {
    const auto it = row_count_.find(raw(system));
    return it != row_count_.end() ? it->second : 0;
}

u32 DocIndex::next_row(CsNameHash system) const {
    const auto it = row_slots_.find(raw(system));
    return it != row_slots_.end() && !it->second.empty() ? it->second.back().slot + 1 : 0;
}

u32 DocIndex::next_actor_slot() const { return actor_slots_.empty() ? 0 : actor_slots_.back().slot + 1; }

std::span<const SlotRef> DocIndex::slots_from(CsNameHash system, u32 first) const {
    const auto it = row_slots_.find(raw(system));
    if (it == row_slots_.end()) return {};
    const std::vector<SlotRef>& list = it->second;
    const auto from = std::lower_bound(list.begin(), list.end(), SlotRef{ActorId{}, 0, first}, slot_less);
    return std::span<const SlotRef>(from, list.end());
}

std::span<const SlotRef> DocIndex::actor_slots_from(u32 first) const {
    const auto from = std::lower_bound(actor_slots_.begin(), actor_slots_.end(), SlotRef{ActorId{}, 0, first}, slot_less);
    return std::span<const SlotRef>(from, actor_slots_.end());
}

u32 DocIndex::pool_refs(CsNameHash system, const PoolKey& key) const {
    const auto it = pools_.find(PoolMapKey{raw(system), key});
    return it != pools_.end() ? it->second : 0;
}

std::span<const ReferrerField> DocIndex::referrers(u64 symbol) const {
    const auto it = referrers_.find(symbol);
    return it != referrers_.end() ? std::span<const ReferrerField>(it->second) : std::span<const ReferrerField>();
}

std::optional<u64> DocIndex::si_model(ActorId id) const {
    const ActorEntry* e = entry(id);
    return e != nullptr ? e->si_model : std::nullopt;
}

std::optional<u64> DocIndex::copied_from(ActorId id) const {
    const ActorEntry* e = entry(id);
    return e != nullptr ? e->copied_from : std::nullopt;
}

u32 DocIndex::si_placements(u64 model) const {
    const auto it = si_count_.find(model);
    return it != si_count_.end() ? it->second : 0;
}

u32 DocIndex::movable_placements(u64 model) const {
    const auto it = movable_count_.find(model);
    return it != movable_count_.end() ? it->second : 0;
}

bool DocIndex::has_si_row(u64 nodeid) const {
    refresh_rows();
    return row_held(nodeid);
}

std::span<const ActorId> DocIndex::rowless_si_placements(u64 model) const {
    refresh_rows();
    const auto it = rowless_.find(model);
    return it != rowless_.end() ? std::span<const ActorId>(it->second) : std::span<const ActorId>();
}

bool DocIndex::is_mesh_body(u64 resource_name) const { return mesh_names_.contains(resource_name); }

void register_doc_index_schema(DocIndexKeys keys, DocIndex::RowReader reader) {
    Registry&             r = registry();
    const std::lock_guard lock(r.mutex);
    r.keys   = std::move(keys);
    r.reader = reader;
}

DocIndexKeys doc_index_keys() {
    Registry&             r = registry();
    const std::lock_guard lock(r.mutex);
    return r.keys;
}

DocIndex::RowReader doc_index_row_reader() noexcept {
    Registry&             r = registry();
    const std::lock_guard lock(r.mutex);
    return r.reader;
}

void set_live_index(const Document& doc, const DocIndex* index) {
    Registry&             r = registry();
    const std::lock_guard lock(r.mutex);
    if (index != nullptr) r.live[&doc] = index;
    else r.live.erase(&doc);
}

const DocIndex& index_of(const Document& doc) {
    if (!perf::mutant("rebuild_index_per_query")) {
        Registry&             r = registry();
        const std::lock_guard lock(r.mutex);
        if (const auto it = r.live.find(&doc); it != r.live.end()) return *it->second;
    }
    thread_local std::deque<DocIndex> fresh;
    if (fresh.size() == 8) fresh.pop_front();
    fresh.push_back(DocIndex::build(doc, doc_index_row_reader(), doc_index_keys()));
    return fresh.back();
}

}  // namespace echo::model
