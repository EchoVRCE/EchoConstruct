#include <ui/views.hpp>
#include <ui/names.hpp>
#include <ui/object_names.hpp>
#include <ui/finding_text.hpp>
#include <ui/inspect.hpp>
#include <ui/open_documents.hpp>
#include <ui/controller.hpp>

#include <echo/persistence/minted_name.hpp>
#include <echo/codecs/collision_model.hpp>
#include <echo/codecs/emitters.hpp>
#include <echo/persistence/edit_ops.hpp>
#include <echo/codecs/tables.hpp>
#include <echo/document-model/doc_index.hpp>
#include <echo/document-model/gameplay.hpp>
#include <echo/document-model/nested_access.hpp>
#include <echo/foundation/primitives.hpp>
#include <echo/foundation/work_counters.hpp>
#include <echo/renderer/look_constants.hpp>
#include <echo/spec-registry/registry.hpp>

#include <algorithm>
#include <unordered_set>
#include <charconv>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <mutex>
#include <numeric>
#include <optional>
#include <tuple>

namespace echo::ui {
namespace {

using registry::ValueKind;

std::string f32_text(f32 v) {
    // Nine significant digits round-trips an IEEE-754 binary32 exactly. An editor that shows a
    // position to six digits and writes back what it showed has silently moved the actor.
    char buffer[32];
    std::snprintf(buffer, sizeof buffer, "%.9g", static_cast<double>(v));
    return buffer;
}

std::string symbol_text(u64 hash, const NameTable& names) {
    const std::string_view name = names.lookup(hash);
    return name.empty() ? display_symbol(names, hash) : std::string(name);
}

std::string_view actor_extra_name(FieldId id) noexcept {
    using codecs::ActorExtra;
    struct Row { ActorExtra which; const char* name; };
    static constexpr Row kRows[] = {
        {ActorExtra::NameSymbol, "name_symbol"}, {ActorExtra::PrefabId, "prefabid"},
        {ActorExtra::NumPooled,  "numpooled"},   {ActorExtra::XfPad0,   "xf_pad0"},
        {ActorExtra::XfPad1,     "xf_pad1"},     {ActorExtra::Bit0,     "bits0_dynamic_prop"},
        {ActorExtra::Bit1,       "bits1"},       {ActorExtra::Bit2,     "bits2"},
        {ActorExtra::Bit3,       "bits3"},       {ActorExtra::Bit4,     "bits4"},
    };
    for (const Row& row : kRows) {
        if (codecs::actor_extra_field(row.which) == id) return row.name;
    }
    return {};
}

// The registry's name for a field of this component's record, empty when we hold none. The two
// synthetic ids the codecs allocate (the record's slot and its bitmap bit) are content with no seat
// on disk, so they are named here rather than in the layout table.
std::string_view field_name_of(const model::ComponentInstance& comp, FieldId id) noexcept {
    if (id == registry::kFieldSlot) return "slot (ordinal position)";
    if (id == registry::kFieldBitmapBit) return "bitmap bit";
    if (id == registry::kFieldCopiedFrom) {
        return comp.system == codecs::static_instance_system() ? "lit as (editor only)" : "copied from (editor only)";
    }
    if (id == registry::kFieldCollisionPreset) return "collision preset (editor only)";
    if (id == registry::kFieldCollisionSurface) return "collision surface (editor only)";
    if (id == registry::kFieldCollisionCustomFlags) return "custom collision flags (editor only)";
    if (id == registry::kFieldCollisionCustomType) return "custom collision type mask (editor only)";
    if (id == registry::kFieldCollisionCustomExclusion) return "custom collision exclusion (editor only)";
    if (id == registry::kFieldCollisionShape) return "collision shape (editor only)";
    if (id == registry::kFieldCosmeticSlots) return "cosmetic slot defaults (editor only)";
    if (id == registry::kFieldCustomizationEdits) return "customization fields (editor only)";
    if (id == registry::kFieldParkedGrab) return "kept grab rows (editor only)";
    if (id == registry::kFieldParkedScript) return "switched-off script rows (editor only)";
    if (comp.system == codecs::actor_extras_system()) return actor_extra_name(id);
    const registry::CrLayout* layout = registry::cr_layout_for_system(comp.system);
    if (layout == nullptr || layout->record == nullptr) return {};
    for (const registry::FieldSpec& field : layout->record->fields) {
        if (field.id == id) return field.name;
    }
    return {};
}

}  // namespace

// ─────────────────────────────────────────────────────────────────────────────
// HierarchyModel
// ─────────────────────────────────────────────────────────────────────────────
void HierarchyModel::clear() {
    roots_.clear();
    child_begin_.clear();
    child_pool_.clear();
    by_id_.clear();
    max_depth_ = 0;
    ids_.clear();
    parent_of_.clear();
    nodeid_.clear();
    depth_.clear();
    depth_count_.clear();
    missing_parent_.clear();
    waiting_for_.clear();
}

bool HierarchyModel::operator==(const HierarchyModel& o) const {
    return roots_ == o.roots_ && child_begin_ == o.child_begin_ && child_pool_ == o.child_pool_ && by_id_ == o.by_id_
           && max_depth_ == o.max_depth_ && ids_ == o.ids_ && parent_of_ == o.parent_of_ && nodeid_ == o.nodeid_
           && depth_ == o.depth_ && missing_parent_ == o.missing_parent_;
}

// Canonical order with document order breaking ties, so a rebuild and an apply agree on equal nodeids.
bool HierarchyModel::sibling_less(const model::Document& doc, u32 a, u32 b) const noexcept {
    if (model::actor_order_less(doc.actors[a], doc.actors[b])) return true;
    if (model::actor_order_less(doc.actors[b], doc.actors[a])) return false;
    return a < b;
}

void HierarchyModel::note_missing(u32 id, u32 missing_parent) {
    missing_parent_[id] = missing_parent;
    waiting_for_[missing_parent].push_back(id);
}

void HierarchyModel::forget_missing(u32 id) {
    const auto it = missing_parent_.find(id);
    if (it == missing_parent_.end()) return;
    const auto waiting = waiting_for_.find(it->second);
    if (waiting != waiting_for_.end()) {
        std::vector<u32>& ids = waiting->second;
        if (const auto at = std::find(ids.begin(), ids.end(), id); at != ids.end()) {
            *at = ids.back();
            ids.pop_back();
        }
        if (ids.empty()) waiting_for_.erase(waiting);
    }
    missing_parent_.erase(it);
}

void HierarchyModel::rebuild(const model::Document& doc) {
    clear();
    const std::size_t n = doc.actors.size();
    if (n == 0) return;

    by_id_.reserve(n * 2);
    ids_.resize(n);
    nodeid_.resize(n);
    for (std::size_t i = 0; i < n; ++i) {
        ids_[i] = static_cast<u32>(doc.actors[i].id);
        nodeid_[i] = doc.actors[i].nodeid;
        by_id_.emplace(ids_[i], static_cast<u32>(i));
    }

    // Two linear passes and three allocations, whatever the actor count: count children per parent,
    // prefix-sum into child_begin_, then scatter. No node objects, no per-node vector.
    parent_of_.assign(n, kInvalid);
    child_begin_.assign(n + 1, 0);
    for (std::size_t i = 0; i < n; ++i) {
        const model::Actor& actor = doc.actors[i];
        if (!actor.parent.has_value()) continue;
        const auto it = by_id_.find(static_cast<u32>(*actor.parent));
        if (it == by_id_.end()) {   // a dangling parent shows up as a root, never as a loss
            note_missing(ids_[i], static_cast<u32>(*actor.parent));
            continue;
        }
        parent_of_[i] = it->second;
        ++child_begin_[it->second + 1];
    }
    for (std::size_t i = 0; i < n; ++i) child_begin_[i + 1] += child_begin_[i];

    child_pool_.resize(child_begin_[n]);
    std::vector<u32> cursor(child_begin_.begin(), child_begin_.end() - 1);
    for (std::size_t i = 0; i < n; ++i) {
        const u32 parent = parent_of_[i];
        if (parent == kInvalid) {
            roots_.push_back(static_cast<u32>(i));
        } else {
            child_pool_[cursor[parent]++] = static_cast<u32>(i);
        }
    }

    // Canonical order, so the tree the user reads is the order the exporter writes and two opens
    // of the same map never differ.
    const auto by_canonical = [&](u32 a, u32 b) { return sibling_less(doc, a, b); };
    std::sort(roots_.begin(), roots_.end(), by_canonical);
    for (std::size_t i = 0; i < n; ++i) {
        std::sort(child_pool_.begin() + child_begin_[i], child_pool_.begin() + child_begin_[i + 1],
                  by_canonical);
    }
    index_depths();
}

void HierarchyModel::set_depth(u32 actor, u32 depth) {
    const u32 was = depth_[actor];
    if (was == depth) return;
    if (was != 0) --depth_count_[was];
    if (depth != 0) {
        if (depth_count_.size() <= depth) depth_count_.resize(depth + 1, 0);
        ++depth_count_[depth];
        max_depth_ = std::max<std::size_t>(max_depth_, depth);
    }
    depth_[actor] = depth;
}

// Depth, by one iterative descent over the adjacency. Actor depth is DATA — the identity tree in `14` §1
// runs four hops and a level's actor tree can run deeper — so the walk uses an explicit stack rather than
// the call stack. Actors on a parent cycle are reached from no root and keep depth 0.
void HierarchyModel::index_depths() {
    depth_.assign(ids_.size(), 0);
    depth_count_.clear();
    max_depth_ = 0;
    std::vector<u32> pending(roots_.begin(), roots_.end());
    while (!pending.empty()) {
        const u32 at = pending.back();
        pending.pop_back();
        const u32 parent = parent_of_[at];
        set_depth(at, parent == kInvalid ? 1 : depth_[parent] + 1);
        for (u32 child : children(at)) pending.push_back(child);
    }
}

// Re-derives the depth of every subtree whose root is a seed. False when a seed sits on a parent cycle.
bool HierarchyModel::redepth(std::span<const u32> seeds) {
    const std::size_t n = ids_.size();
    scratch_depth_.assign(n, 0);
    for (u32 seed : seeds) scratch_depth_[seed] = 1;
    std::vector<u32> pending;
    for (u32 seed : seeds) {
        bool covered = false;
        std::size_t steps = 0;
        for (u32 up = parent_of_[seed]; up != kInvalid && !covered; up = parent_of_[up]) {
            if (up == seed || ++steps > n) return false;
            covered = scratch_depth_[up] != 0;
        }
        if (covered) continue;   // an ancestor's walk reaches it
        pending.push_back(seed);
        while (!pending.empty()) {
            const u32 at = pending.back();
            pending.pop_back();
            const u32 parent = parent_of_[at];
            set_depth(at, parent == kInvalid ? 1 : depth_[parent] == 0 ? 0 : depth_[parent] + 1);
            for (u32 child : children(at)) pending.push_back(child);
        }
    }
    while (max_depth_ > 0 && (max_depth_ >= depth_count_.size() || depth_count_[max_depth_] == 0)) --max_depth_;
    return true;
}

// Inserts into a parent's range [child_begin_[parent], cursor[parent]), which has room for it.
void HierarchyModel::insert_sibling(const model::Document& doc, u32 parent, u32 child, std::vector<u32>& cursor) {
    const auto less = [&](u32 a, u32 b) { return sibling_less(doc, a, b); };
    if (parent == kInvalid) {
        roots_.insert(std::upper_bound(roots_.begin(), roots_.end(), child, less), child);
        return;
    }
    const auto first = child_pool_.begin() + child_begin_[parent];
    const auto last = child_pool_.begin() + cursor[parent];
    const auto at = std::upper_bound(first, last, child, less);
    std::move_backward(at, last, last + 1);
    *at = child;
    ++cursor[parent];
}

HierarchyModel::Update HierarchyModel::apply(std::span<const model::SceneDelta> deltas, const model::Document& doc) {
    using model::DeltaKind;
    struct Membership {
        bool present{};          // its last ActorAdded/ActorRemoved was an add
        u32  position{kInvalid}; // where it now sits, when present
    };
    std::unordered_map<u32, Membership> membership;   // every id an ActorAdded or ActorRemoved names
    std::vector<u32>                    named;        // ids a TransformChanged or ComponentChanged names
    for (const model::SceneDelta& d : deltas) {
        switch (d.kind) {
            case DeltaKind::Reset: rebuild(doc); return Update::Rebuilt;
            case DeltaKind::ActorAdded: membership[static_cast<u32>(d.actor)].present = true; break;
            case DeltaKind::ActorRemoved: membership[static_cast<u32>(d.actor)].present = false; break;
            case DeltaKind::TransformChanged:
            case DeltaKind::ComponentChanged: named.push_back(static_cast<u32>(d.actor)); break;
            // A slot renumber rewrites slot words; the tree holds none.
            case DeltaKind::SlotsShifted:
            case DeltaKind::ResourceChanged:
            case DeltaKind::LookChanged:
            case DeltaKind::LevelChanged:
            case DeltaKind::LightChanged: break;
        }
    }
    if (membership.empty() && named.empty()) return Update::Unchanged;

    const std::size_t n_old = ids_.size();
    const std::size_t n_new = doc.actors.size();
    // An id an ActorAdded or ActorRemoved names leaves its old row (if it had one) and enters its new one (if present).
    std::vector<u32> leaving;    // old indices, sorted
    std::vector<u32> entering;   // new indices, sorted
    if (!membership.empty()) {
        bool any_present = false;
        for (const auto& [id, m] : membership) any_present = any_present || m.present;
        const model::DocIndex* index = any_present ? &model::index_of(doc) : nullptr;
        for (auto& [id, m] : membership) {
            if (const auto was = by_id_.find(id); was != by_id_.end()) leaving.push_back(was->second);
            if (!m.present) continue;
            const std::optional<std::size_t> at = index->position(static_cast<ActorId>(id));
            if (!at || *at >= n_new || static_cast<u32>(doc.actors[*at].id) != id) {
                rebuild(doc);
                return Update::Rebuilt;
            }
            m.position = static_cast<u32>(*at);
            entering.push_back(m.position);
        }
        std::sort(leaving.begin(), leaving.end());
        std::sort(entering.begin(), entering.end());
    }
    if (n_old - leaving.size() + entering.size() != n_new) {
        rebuild(doc);
        return Update::Rebuilt;
    }

    // Survivors keep their relative order, so old -> new is a merge of the two sorted lists.
    const bool renumbered = !leaving.empty() || !entering.empty();
    if (renumbered) {
        remap_.resize(n_old);
        u32         next = 0;
        std::size_t li = 0, ei = 0;
        for (u32 o = 0; o < n_old; ++o) {
            if (li < leaving.size() && leaving[li] == o) {
                remap_[o] = kInvalid;
                ++li;
                continue;
            }
            while (ei < entering.size() && entering[ei] == next) ++ei, ++next;
            remap_[o] = next++;
        }
        for (; ei < entering.size(); ++ei, ++next) {
            if (entering[ei] != next) {
                rebuild(doc);
                return Update::Rebuilt;
            }
        }
    }
    const auto to_new = [&](u32 old_index) { return renumbered ? remap_[old_index] : old_index; };

    // The actors whose parent or sibling key may have changed: those entering, those the batch names, the
    // surviving children of a leaving actor, and roots waiting for an entering id.
    std::vector<u32> suspects;   // new indices
    suspects.insert(suspects.end(), entering.begin(), entering.end());
    for (u32 id : named) {
        if (membership.contains(id)) continue;
        const auto it = by_id_.find(id);
        if (it == by_id_.end()) continue;   // named by a delta, gone again within the batch
        suspects.push_back(to_new(it->second));
    }
    for (u32 o : leaving) {
        for (u32 child : children(o))
            if (to_new(child) != kInvalid) suspects.push_back(to_new(child));
    }
    for (const auto& [id, m] : membership) {
        if (!m.present) continue;
        const auto waiting = waiting_for_.find(id);
        if (waiting == waiting_for_.end()) continue;
        for (u32 child : waiting->second) {
            if (membership.contains(child)) continue;
            if (const auto it = by_id_.find(child); it != by_id_.end()) suspects.push_back(to_new(it->second));
        }
    }
    std::sort(suspects.begin(), suspects.end());
    suspects.erase(std::unique(suspects.begin(), suspects.end()), suspects.end());

    // Old index of each new index, for the survivors among the suspects.
    const auto old_of = [&](u32 new_index) -> u32 {
        const u32 id = static_cast<u32>(doc.actors[new_index].id);
        if (membership.contains(id)) return kInvalid;
        const auto it = by_id_.find(id);
        return it == by_id_.end() ? kInvalid : it->second;
    };
    const auto resolve = [&](const model::Actor& actor) -> u32 {
        if (!actor.parent) return kInvalid;
        const u32 parent = static_cast<u32>(*actor.parent);
        if (const auto m = membership.find(parent); m != membership.end()) return m->second.present ? m->second.position : kInvalid;
        const auto it = by_id_.find(parent);
        return it == by_id_.end() ? kInvalid : to_new(it->second);
    };
    for (u32 o : leaving) forget_missing(ids_[o]);   // before a re-entering id notes its new parent
    struct Placement { u32 actor; u32 parent; };
    const bool keep_renamed = perf::mutant("hierarchy_keeps_renamed");   // must-fail: a renamed sibling keeps its spot
    std::vector<Placement> placed;   // new indices whose list membership or sibling key changed
    for (u32 s : suspects) {
        const model::Actor& actor = doc.actors[s];
        const u32 parent = resolve(actor);
        forget_missing(static_cast<u32>(actor.id));
        if (parent == kInvalid && actor.parent) note_missing(static_cast<u32>(actor.id), static_cast<u32>(*actor.parent));
        const u32 o = old_of(s);
        if (o == kInvalid) {
            if (entering.empty() || !std::binary_search(entering.begin(), entering.end(), s)) {
                rebuild(doc);   // a named survivor the old tree does not hold
                return Update::Rebuilt;
            }
            placed.push_back({s, parent});
            continue;
        }
        const u32 old_parent = parent_of_[o];
        const bool same_list = old_parent == kInvalid ? parent == kInvalid
                                                      : parent != kInvalid && to_new(old_parent) == parent;
        if (!same_list || (!(nodeid_[o] == actor.nodeid) && !keep_renamed)) placed.push_back({s, parent});
    }
    if (!renumbered && placed.empty()) return Update::Unchanged;
    if (leaving.size() + placed.size() > n_new / 8 + 8 || n_new == 0) {
        rebuild(doc);
        return Update::Rebuilt;
    }

    // Per-index arrays in the new numbering. Placed actors get their parent below.
    for (u32 o : leaving) {
        if (depth_[o] != 0) --depth_count_[depth_[o]];
        by_id_.erase(ids_[o]);
    }
    if (renumbered) {
        scratch_ids_.resize(n_new);
        scratch_parent_.resize(n_new);
        scratch_nodeid_.resize(n_new);
        scratch_depth_.resize(n_new);
        for (u32 o = 0; o < n_old; ++o) {
            const u32 at = remap_[o];
            if (at == kInvalid) continue;
            scratch_ids_[at] = ids_[o];
            scratch_parent_[at] = parent_of_[o] == kInvalid ? kInvalid : remap_[parent_of_[o]];
            scratch_nodeid_[at] = nodeid_[o];
            scratch_depth_[at] = depth_[o];
        }
        for (u32 at : entering) {
            scratch_ids_[at] = static_cast<u32>(doc.actors[at].id);
            scratch_depth_[at] = 0;
        }
        ids_.swap(scratch_ids_);
        parent_of_.swap(scratch_parent_);
        nodeid_.swap(scratch_nodeid_);
        depth_.swap(scratch_depth_);
        const u32 first_moved = std::min(leaving.empty() ? kInvalid : leaving.front(),
                                         entering.empty() ? kInvalid : entering.front());
        for (u32 i = first_moved; i < n_new; ++i) by_id_[ids_[i]] = i;
    }
    for (const Placement& p : placed) {
        parent_of_[p.actor] = p.parent;
        nodeid_[p.actor] = doc.actors[p.actor].nodeid;
    }

    // The adjacency in the new numbering: every list keeps its unplaced members in order, then each placed
    // actor goes in at its canonical spot.
    std::vector<u32> placed_at;
    placed_at.reserve(placed.size());
    for (const Placement& p : placed) placed_at.push_back(p.actor);
    std::sort(placed_at.begin(), placed_at.end());
    const auto kept = [&](u32 old_index) {
        const u32 at = to_new(old_index);
        return at != kInvalid && !std::binary_search(placed_at.begin(), placed_at.end(), at);
    };
    scratch_begin_.assign(n_new + 1, 0);
    for (std::size_t i = 0; i < n_new; ++i)
        if (parent_of_[i] != kInvalid) ++scratch_begin_[parent_of_[i] + 1];
    for (std::size_t i = 0; i < n_new; ++i) scratch_begin_[i + 1] += scratch_begin_[i];
    scratch_pool_.resize(scratch_begin_[n_new]);
    scratch_cursor_.assign(scratch_begin_.begin(), scratch_begin_.end() - 1);
    for (u32 o = 0; o + 1 < child_begin_.size(); ++o) {
        const u32 parent = to_new(o);
        if (parent == kInvalid) continue;
        for (u32 child : children(o))
            if (kept(child)) scratch_pool_[scratch_cursor_[parent]++] = to_new(child);
    }
    scratch_roots_.clear();
    for (u32 root : roots_)
        if (kept(root)) scratch_roots_.push_back(to_new(root));
    child_begin_.swap(scratch_begin_);
    child_pool_.swap(scratch_pool_);
    roots_.swap(scratch_roots_);
    for (const Placement& p : placed) insert_sibling(doc, p.parent, p.actor, scratch_cursor_);

    if (!redepth(placed_at)) {
        rebuild(doc);
        return Update::Rebuilt;
    }
    return Update::Updated;
}

std::span<const u32> HierarchyModel::children(u32 actor_index) const noexcept {
    if (static_cast<std::size_t>(actor_index) + 1 >= child_begin_.size()) return {};
    const u32 from = child_begin_[actor_index];
    const u32 to = child_begin_[actor_index + 1];
    return std::span<const u32>(child_pool_.data() + from, to - from);
}

u32 HierarchyModel::index_of(ActorId id) const noexcept {
    const auto it = by_id_.find(static_cast<u32>(id));
    return it == by_id_.end() ? kInvalid : it->second;
}

// ─────────────────────────────────────────────────────────────────────────────
// Labels
// ─────────────────────────────────────────────────────────────────────────────
// A stock actor's plaintext name is not in the archive — the actor table carries rad_hash(name) —
// so a label is RECOVERED or it is a hash, and the four sources are tried in order of how directly
// they name THIS actor. Nothing is invented: an unrecovered actor reads as its nodeid.
namespace {

struct RecoveredName {
    std::string text;   // empty when nothing resolved
    LabelSource      source{LabelSource::Hash};
};

RecoveredName recovered_name(const model::Actor& actor, const NameTable& names) {
    // A kit copy's stored name is its identity, so it reads as its member does; an unnamed member's copy is named after
    // what it draws or is, as any unnamed object. "minted-raw" (must-fail) skips it.
    if (!perf::mutant("minted-raw") && persistence::is_minted_name(actor.name)) {
        const std::optional<persistence::MintedName> minted = persistence::parse_minted(actor.name);
        if (!minted) return {};
        std::string member = !minted->member_local.empty() ? minted->member_local : std::string(names.lookup(minted->member_nodeid));
        if (member.empty()) return {};
        return {std::move(member), LabelSource::Minted};
    }
    // Such a copy reads as its source does: the source's recovered name, else the same symbols the source has.
    if (const std::optional<u64> source = persist::copied_nodeid(actor.name)) {
        if (const std::string_view stock = names.lookup(*source); !stock.empty()) return {std::string(stock), LabelSource::Nodeid};
    } else {
        if (!actor.name.empty()) return {persistence::shown_actor_name(actor.name), LabelSource::Authored};
        if (const std::string_view own = names.lookup(static_cast<u64>(actor.nodeid)); !own.empty()) {
            return {std::string(own), LabelSource::Nodeid};
        }
    }
    // The per-actor columns the frozen model::Actor cannot hold (D-17) ride on a synthetic
    // component, and two of them are symbols worth trying: the actor's own sparse name symbol, and
    // the prefab it was instanced from.
    const model::ComponentInstance* extras =
        model::find_component(actor, codecs::actor_extras_system(),
                              codecs::actor_extras_instance_name());
    if (extras == nullptr) return {};
    const FieldId name_field = codecs::actor_extra_field(codecs::ActorExtra::NameSymbol);
    const FieldId prefab_field = codecs::actor_extra_field(codecs::ActorExtra::PrefabId);
    u64 name_symbol = 0;
    u64 prefab = 0;
    for (const auto& field : extras->fields) {
        const Symbol64* symbol = std::get_if<Symbol64>(&field.second.v);
        if (symbol == nullptr) continue;
        if (field.first == name_field) name_symbol = static_cast<u64>(*symbol);
        if (field.first == prefab_field) prefab = static_cast<u64>(*symbol);
    }
    if (const std::string_view n = names.lookup(name_symbol); !n.empty()) return {std::string(n), LabelSource::NameSymbol};
    if (const std::string_view n = names.lookup(prefab); !n.empty()) return {std::string(n), LabelSource::Prefab};
    return {};
}

// The words shown for a recovered name, without the number that tells copies apart.
std::string plain_name(const RecoveredName& name, const NameTable& names) {
    switch (name.source) {
    case LabelSource::Authored: return plain_stored_name(name.text, names);
    case LabelSource::Minted:   // "Blue goal" is words already; "scoreboard" and "goal_frame" are the game's
        return name.text.find('_') == std::string::npos && !(name.text.front() >= 'a' && name.text.front() <= 'z') ? name.text : plain_object_name(name.text);
    default: return plain_object_name(name.text);
    }
}

}  // namespace

namespace {

model::LevelMode outline_mode(const model::Document& doc) {
    model::StoredMode mode = doc.level.mode;
    if (mode == model::StoredMode::Unset) mode = model::inferred_mode(!model::gameplay::read_gameplay(doc).goals.empty(), false);
    switch (mode) {
    case model::StoredMode::Arena: return model::LevelMode::Arena;
    case model::StoredMode::Combat: return model::LevelMode::Combat;
    default: return model::LevelMode::Social;
    }
}

// The outlines of the documents in use. One rebuild per document per structure edit, rename or mode change, shared by
// the Hierarchy and every label.
class LabelOutlines {
public:
    std::mutex busy;   // held by the caller for as long as it reads the outline

    const ActorOutline& of(const model::Document& doc, const NameTable& names, const EditorController* editor);

private:
    struct Inputs {
        const model::Actor*     actors{};
        std::size_t             count{};
        u64                     revision{};
        u64                     generation{};
        const EditorController* editor{};
        u64                     label_revision{};
        u64                     document_generation{};
        u64                     hierarchy_rebuilds{};
        model::LevelMode        mode{};
        bool                    operator==(const Inputs&) const = default;
    };
    struct Cached {
        const model::Document* doc{};
        Inputs                 inputs;
        bool                   built{};
        ActorOutline           outline;
    };
    std::vector<Cached> kept_;   // a few documents, so two labelled in turn do not rebuild each other out
};

const ActorOutline& LabelOutlines::of(const model::Document& doc, const NameTable& names, const EditorController* editor) {
    const Inputs inputs{doc.actors.data(), doc.actors.size(), structure_revision(), naming_generation(), editor,
                        editor != nullptr ? editor->label_revision() : 0, editor != nullptr ? editor->document_generation() : 0,
                        editor != nullptr ? editor->counters().hierarchy_rebuilds : 0,
                        editor != nullptr ? editor->validation().mode() : outline_mode(doc)};
    auto it = std::ranges::find(kept_, &doc, &Cached::doc);
    if (it == kept_.end()) {
        if (kept_.size() == 4) kept_.erase(kept_.begin());
        it = kept_.insert(kept_.end(), Cached{&doc});
    }
    if (!it->built || it->inputs != inputs) {
        if (editor != nullptr) {
            it->outline.rebuild_for(*editor);
        } else {   // a session with no controller: no Hierarchy panel and no renames
            HierarchyModel hierarchy;
            hierarchy.rebuild(doc);
            it->outline.rebuild(doc, names, hierarchy, EditorLabels{}, inputs.mode);
        }
        it->inputs = inputs;
        it->built = true;
    }
    return it->outline;
}

LabelOutlines& label_outlines() {
    static LabelOutlines all;
    return all;
}

// The Hierarchy's label for an actor of an open document (FWR-179), for a caller that holds no outline: built by
// ActorOutline::rebuild_for, the Hierarchy's own entry point, so the user's renames, the validation mode and the
// session's tree are the Hierarchy's by construction (PT-P7B-AUDIT2 R3-1). A rename takes its actor out of its group's
// numbering, so an outline built without the renames hands a sibling its neighbour's row (PT-P7B-AUDIT2 B2).
std::optional<std::string> hierarchy_label(const model::Actor& actor, const NameTable& names) {
    const model::Document* doc = open_document_holding(names, actor);
    if (doc == nullptr) return std::nullopt;
    const DocumentEditor edited = document_editor(*doc);
    // Off the editor's thread its renames may be changing under us, and no label beats a neighbour's.
    if (edited.edited && edited.editor == nullptr) return std::nullopt;
    LabelOutlines&         outlines = label_outlines();
    const std::scoped_lock hold(outlines.busy);
    const std::string&     label = outlines.of(*doc, names, edited.editor)[static_cast<u32>(&actor - doc->actors.data())].label;
    if (label.empty()) return std::nullopt;
    return label;
}

}  // namespace


std::string actor_label(const model::Actor& actor, const NameTable& names) {
    return actor_label_of(actor, names).text;
}

std::string shown_object_name(const model::Actor& actor) {
    const NameTable* const names = on_naming_thread() ? display_refs().names : nullptr;
    if (names != nullptr) return actor_label(actor, *names);
    if (!actor.name.empty() && !persist::copied_nodeid(actor.name)) {
        static const NameTable none;
        return plain_stored_name(persistence::shown_actor_name(actor.name), none);
    }
    const u64 model = actor_model_asset(actor);
    if (model == 0) return std::string(actor_kind_name(actor_kind_of(actor, false)));
    const std::string known = foundation::id_name(model, foundation::IdKind::Asset);
    return known.starts_with("unnamed ") ? std::string("Prop") : plain_object_name(known);
}

std::string copy_name_base(const model::Actor& actor, const NameTable& names) {
    const RecoveredName name = recovered_name(actor, names);
    if (name.source == LabelSource::Hash) return {};
    if (name.source == LabelSource::Minted) {   // a new copy takes its member's name as its base
        const std::optional<persistence::MintedName> minted = persistence::parse_minted(actor.name);
        if (!minted) return {};
        if (!minted->member_local.empty()) return minted->member_local;
        return std::string(names.lookup(minted->member_nodeid));
    }
    const std::string_view text = name.text;
    return std::string(text.substr(text.find_last_of('/') + 1));
}

std::string name_actors_in(std::string message, const model::Document& doc, const ActorOutline& outline) {
    static constexpr std::string_view kPrefix = "actor ";
    for (std::size_t at = message.find(kPrefix); at != std::string::npos; at = message.find(kPrefix, at + 1)) {
        const std::size_t digits = at + kPrefix.size();
        std::size_t end = digits;
        while (end < message.size() && std::isdigit(static_cast<unsigned char>(message[end])) != 0) ++end;
        if (end == digits || end - digits > 20) continue;
        const u64 nodeid = std::strtoull(message.c_str() + digits, nullptr, 10);
        const auto actor = std::find_if(doc.actors.begin(), doc.actors.end(),
                                        [&](const model::Actor& a) { return static_cast<u64>(a.nodeid) == nodeid; });
        const auto index = static_cast<std::size_t>(actor - doc.actors.begin());
        if (actor == doc.actors.end() || index >= outline.size()) continue;
        const std::string label = "'" + outline[static_cast<u32>(index)].label + "'";
        message.replace(at, end - at, label);
        at += label.size() - 1;
    }
    return message;
}

std::string script_object_label(std::string object_label, bool level_host) {
    if (object_label.empty()) object_label = "an object with no name";
    return level_host ? "Level rules (" + object_label + ")" : object_label;
}

void rank_same_named(std::vector<std::string>& labels, std::span<const Vec3> at) {
    if (perf::mutant("attached_twins_unranked")) return;
    std::unordered_map<std::string, std::size_t> named;
    for (const std::string& label : labels) ++named[label];
    std::unordered_map<std::string, std::size_t> ranked;
    for (std::size_t i = 0; i < labels.size(); ++i) {
        const std::size_t twins = named[labels[i]];
        if (twins < 2) continue;
        const std::size_t rank = ++ranked[labels[i]];
        const Vec3 p = i < at.size() ? at[i] : Vec3{};
        labels[i] += " (" + std::to_string(rank) + " of " + std::to_string(twins) + ", at " + std::to_string(std::lround(p.x)) + ", " +
                     std::to_string(std::lround(p.y)) + ", " + std::to_string(std::lround(p.z)) + ")";
    }
}

std::string component_label(const model::ComponentInstance& comp, const NameTable& names) {
    const registry::CrLayout* layout = registry::cr_layout_for_system(comp.system);
    const std::string instance = display_symbol(names, static_cast<u64>(comp.instance_name));
    if (layout != nullptr) return std::string(layout->type_name) + "  [" + instance + "]";
    // The column carrier's instance name is one this editor invents, so showing its hash tells the
    // reader nothing they can act on.
    if (comp.system == codecs::actor_extras_system()) return "actor columns (CActorDataResource)";
    return display_symbol(names, static_cast<u64>(comp.system)) + "  [" + instance + "]";
}

namespace {

struct KindText {
    std::string_view name;
    std::string_view folder;
    std::string_view key;
};

constexpr KindText kKindText[kActorKindCount] = {
    {"Marker", "Markers", "point"},
    {"Group", "Groups", "group"},
    {"Static prop", "Static props", "static_mesh"},
    {"Prop", "Props", "prop"},
    {"Model", "Models", "model"},
    {"Animated model", "Animated models", "animated_model"},
    {"Effect", "Effects", "effect"},
    {"Script", "Scripts", "script"},
    {"Trigger", "Triggers", "event"},
    {"Object list", "Object lists", "list"},
    {"Disc", "Discs", "disc"},
    {"Camera", "Cameras", "camera"},
    {"Grab point", "Grab points", "grab_point"},
    {"Screen", "Screens", "ui_panel"},
    {"Platform", "Platforms", "platform"},
    {"Detail area", "Detail areas", "lod_region"},
    {"Team object", "Team objects", "team"},
    {"Gameplay", "Gameplay", "gameplay"},
};

const KindText& kind_text(ActorKind kind) noexcept {
    const auto at = static_cast<std::size_t>(kind);
    return kKindText[at < kActorKindCount ? at : 0];
}

// Every model component keeps its asset symbol at field 21: `asset` on CStaticInstanceModelCR and
// CInstanceModelCR, `init.modelasset` on CModelCR (spec-registry layouts.cpp / cr_shapes.gen.cpp).
constexpr FieldId kModelAssetField{21};

bool type_is(std::string_view type_name, std::string_view stem) noexcept {
    return type_name.starts_with(stem) && type_name.size() > stem.size()
           && type_name.substr(stem.size()).starts_with("CR");
}

bool mesh_kind(ActorKind kind) noexcept {
    return kind == ActorKind::StaticMesh || kind == ActorKind::Prop || kind == ActorKind::Model
           || kind == ActorKind::AnimatedModel;
}

u64 group_key(ActorKind kind, u32 mesh_group) noexcept {
    return (static_cast<u64>(kind) << 32) | mesh_group;
}

}  // namespace

std::string_view actor_kind_name(ActorKind kind) noexcept { return kind_text(kind).name; }
std::string_view actor_kind_folder(ActorKind kind) noexcept { return kind_text(kind).folder; }
std::string_view actor_kind_key(ActorKind kind) noexcept { return kind_text(kind).key; }

namespace {

// What one component system contributes to its actor's kind. The registry lookup is a linear scan
// that hashes type names, so the outline resolves each system once per rebuild, not per component.
enum Trait : u32 {
    kDisc = 1u << 0, kCamera = 1u << 1, kUiPanel = 1u << 2, kGrab = 1u << 3, kTeam = 1u << 4,
    kPlatform = 1u << 5, kStaticMesh = 1u << 6, kProp = 1u << 7, kModel = 1u << 8, kAnimation = 1u << 9,
    kEffect = 1u << 10, kScript = 1u << 11, kEvent = 1u << 12, kList = 1u << 13, kLod = 1u << 14,
    kGameplay = 1u << 15, kSound = 1u << 16, kCanvas = 1u << 17, kDecal = 1u << 18, kWaypoint = 1u << 19,
};
constexpr u32 kHasModelAsset = kStaticMesh | kProp | kModel;

u32 traits_of_system(CsNameHash system) noexcept {
    const registry::CrLayout* layout = registry::cr_layout_for_system(system);
    if (layout == nullptr) return 0;
    struct Stem { std::string_view stem; u32 trait; };
    static constexpr Stem kStems[] = {
        {"CR15SpawnPoint", kGameplay}, {"CR15FlagBase", kGameplay}, {"CR15Trigger", kGameplay},
        {"CR15Frisbee", kDisc}, {"CR15NetSpectatorCamera", kCamera}, {"CR15UIPage", kUiPanel},
        {"CR15SyncGrab", kGrab}, {"CR15Team", kTeam}, {"CPlatform", kPlatform}, {"CR15Platform", kPlatform},
        {"CStaticInstanceModel", kStaticMesh}, {"CInstanceModel", kProp}, {"CModel", kModel},
        {"CAnimation", kAnimation}, {"CParticleEffect", kEffect}, {"CScript", kScript}, {"CEvent", kEvent},
        {"CList", kList}, {"CLODRegion", kLod}, {"CSound", kSound}, {"CAmbientSound", kSound},
        {"CCanvasUI", kCanvas}, {"CSharedCanvasUI", kCanvas}, {"CR15UIPage2", kCanvas}, {"CDecal", kDecal}, {"CR15NetAIWaypoint", kWaypoint},
    };
    for (const Stem& s : kStems) {
        if (type_is(layout->type_name, s.stem)) return s.trait;
    }
    return 0;
}

class TraitCache {
public:
    u32 of(CsNameHash system) {
        if (system == last_system_) return last_;   // an object's components come in runs of one type
        const auto [it, added] = traits_.try_emplace(static_cast<u64>(system), 0u);
        if (added) it->second = traits_of_system(system);
        last_system_ = system;
        return last_ = it->second;
    }

    // The field of that name on the system's component; null when it has none.
    model::FieldRef field(CsNameHash system, std::string_view name) {
        const auto [it, added] = fields_.try_emplace(static_cast<u64>(system));
        if (added)
            if (const Result<model::FieldRef> ref = model::FieldAccess::resolve(system, name); ref.has_value()) it->second = ref.value();
        return it->second;
    }

private:
    CsNameHash                               last_system_{};
    u32                                      last_{};
    std::unordered_map<u64, u32>             traits_;
    std::unordered_map<u64, model::FieldRef> fields_;   // one field is asked of each system
};

u32 actor_traits(const model::Actor& actor, TraitCache& cache) {
    u32 traits = 0;
    for (const model::ComponentInstance& comp : actor.components) traits |= cache.of(comp.system);
    return traits;
}

// A gameplay role wins over what the actor draws, and a model wins over the logic riding on it.
ActorKind kind_from_traits(u32 t, bool has_children) noexcept {
    if (t & kDisc) return ActorKind::Disc;
    if (t & kGameplay) return ActorKind::Gameplay;
    if (t & kCamera) return ActorKind::Camera;
    if (t & kUiPanel) return ActorKind::UiPanel;
    if (t & kGrab) return ActorKind::GrabPoint;
    if (t & kTeam) return ActorKind::Team;
    if (t & kPlatform) return ActorKind::Platform;
    if (t & kStaticMesh) return ActorKind::StaticMesh;
    if (t & kModel) return (t & kAnimation) ? ActorKind::AnimatedModel : ActorKind::Model;
    if (t & kProp) return ActorKind::Prop;
    if (t & kEffect) return ActorKind::Effect;
    if (t & kEvent) return ActorKind::Event;
    if (t & kCanvas) return ActorKind::UiPanel;   // the script on a screen only runs it
    if (t & kList) return ActorKind::List;
    if (t & kScript) return ActorKind::Script;
    if (t & kLod) return ActorKind::LodRegion;
    return has_children ? ActorKind::Group : ActorKind::Point;
}

// An actor can carry several model components, held in a different order after a reopen; the
// first in canonical order names it.
u64 model_asset(const model::Actor& actor, TraitCache& cache) {
    const model::ComponentInstance* chosen = nullptr;
    u64 chosen_asset = 0;
    for (const model::ComponentInstance& comp : actor.components) {
        if ((cache.of(comp.system) & kHasModelAsset) == 0) continue;
        if (chosen != nullptr && !model::component_order_less(comp, *chosen)) continue;
        for (const auto& field : comp.fields) {
            if (field.first != kModelAssetField) continue;
            const Symbol64* symbol = std::get_if<Symbol64>(&field.second.v);
            const u64 asset = symbol == nullptr ? 0 : static_cast<u64>(*symbol);
            if (asset != 0 && asset != ~0ull) {
                chosen = &comp;
                chosen_asset = asset;
                break;
            }
        }
    }
    return chosen_asset;
}

// What an object nobody named is, in one word.
std::string_view plain_kind(ActorKind kind, u32 traits) noexcept {
    if (mesh_kind(kind)) return "Prop";
    const bool plain = kind == ActorKind::Point || kind == ActorKind::List || kind == ActorKind::Script || kind == ActorKind::Group;
    if (plain && (traits & kCanvas) != 0) return "Screen";
    if (plain && kind != ActorKind::Script && (traits & kSound) != 0) return "Sound";
    if (kind == ActorKind::Point && (traits & kDecal) != 0) return "Decal";
    if (kind == ActorKind::Point && (traits & kWaypoint) != 0) return "Bot waypoint";
    return actor_kind_name(kind);
}

// The assets the object's components with `trait` name in `field`, in canonical order.
void part_assets(const model::Actor& actor, TraitCache& cache, u32 trait, std::string_view field, std::vector<u64>& out) {
    std::vector<const model::ComponentInstance*> parts;
    for (const model::ComponentInstance& comp : actor.components)
        if (cache.of(comp.system) == trait) parts.push_back(&comp);
    std::ranges::sort(parts, [](const auto* a, const auto* b) { return model::component_order_less(*a, *b); });
    for (const model::ComponentInstance* comp : parts) {
        const model::FieldRef at = cache.field(comp->system, field);
        const model::FieldValue* const value = at.is_null() ? nullptr : model::FieldAccess::read(*comp, at);
        if (value == nullptr) continue;
        const Symbol64* const symbol = std::get_if<Symbol64>(&value->v);   // an effect's name; a script's is a plain number
        const u64* const      number = std::get_if<u64>(&value->v);
        const u64             asset = symbol != nullptr ? static_cast<u64>(*symbol) : number != nullptr ? *number : 0;
        if (asset != 0) out.push_back(asset);
    }
}

// The game's name for what an object with no name of its own is called after: its model, its effect, or the script that
// sets it apart, the one the fewest others run (`scripts` holds them in canonical order, `uses` each one's objects).
std::string_view part_game_name(const model::Actor& actor, ActorKind kind, u32 traits, const NameTable& names, TraitCache& cache,
                                std::span<const u64> scripts, const std::unordered_map<u64, u32>& uses) {
    if (kind == ActorKind::Disc || kind == ActorKind::Camera) return {};
    if ((traits & kHasModelAsset) != 0)
        if (const std::string_view model = names.lookup(model_asset(actor, cache)); !model.empty()) return model;
    if (kind == ActorKind::Effect) {
        std::vector<u64> effects;
        part_assets(actor, cache, kEffect, "assetname", effects);
        for (const u64 effect : effects)
            if (const std::string_view name = names.lookup(effect); !name.empty()) return name;
    }
    std::string_view best;
    u32              fewest = ~0u;
    for (const u64 script : scripts) {
        const auto             used = uses.find(script);
        const u32              count = used == uses.end() ? 1 : used->second;
        const std::string_view name = count < fewest ? names.lookup(script) : std::string_view{};
        if (!name.empty()) best = name, fewest = count;
    }
    return best;
}

// "Door tube A script": the part's words, then what the object is unless they say so. A model says it by itself.
std::string part_words(std::string_view game_name, ActorKind kind, u32 traits) {
    const std::string_view what = plain_kind(kind, traits);
    if (game_name.ends_with("_sm")) game_name.remove_suffix(3);   // a script's "state machine"
    std::string called = plain_object_name(game_name);
    if (called.empty()) return std::string(what);
    if ((traits & kHasModelAsset) != 0 || contains_ignore_case(called, what)) return called;
    called += ' ';
    called += static_cast<char>(what[0] - 'A' + 'a');
    return called.append(what.substr(1));
}

}  // namespace

ActorLabel actor_label_of(const model::Actor& actor, const NameTable& names) {
    const RecoveredName name = recovered_name(actor, names);
    if (std::optional<std::string> shown = hierarchy_label(actor, names)) return {std::move(*shown), name.source};
    if (name.source != LabelSource::Hash) return {plain_name(name, names), name.source};
    TraitCache traits;
    const u32  has = actor_traits(actor, traits);
    const ActorKind kind = kind_from_traits(has, false);
    std::vector<u64> scripts;
    if ((has & kScript) != 0) part_assets(actor, traits, kScript, "scriptasset", scripts);
    return {part_words(part_game_name(actor, kind, has, names, traits, scripts, {}), kind, has), LabelSource::Hash};
}

namespace {

std::unordered_map<u32, std::string> gameplay_labels(const model::Document& doc, std::span<const OutlineEntry> entries,
                                                     model::LevelMode level_mode) {
    std::unordered_map<u32, std::string> out;
    if (std::none_of(entries.begin(), entries.end(), [](const OutlineEntry& e) { return e.kind == ActorKind::Gameplay; })) {
        return out;
    }
    namespace gp = model::gameplay;
    const gp::Gameplay pieces = gp::read_gameplay(doc);
    const gp::Mode     mode = level_mode == model::LevelMode::Arena    ? gp::Mode::Arena
                              : level_mode == model::LevelMode::Combat ? gp::Mode::Combat
                                                                       : gp::Mode::Social;
    for (const gp::Spawn& s : pieces.spawns) {
        std::string label = gp::spawn_label(s, mode);
        label = label.substr(0, label.find(" (id "));
        if (const std::size_t at = label.find(" Spawn"); at != std::string::npos) label.replace(at, 6, s.kind == gp::SpawnKind::Protected ? " protected spawn" : " spawn");
        out[static_cast<u32>(s.actor)] = std::move(label);
    }
    for (const gp::Goal& g : pieces.goals) {
        out[static_cast<u32>(g.actor)] = g.team ? std::string(gp::team_name(*g.team)) + " goal" : std::string("Goal");
    }
    return out;
}

}  // namespace

ActorKind actor_kind_of(const model::Actor& actor, bool has_children) noexcept {
    TraitCache cache;
    return kind_from_traits(actor_traits(actor, cache), has_children);
}

u64 actor_model_asset(const model::Actor& actor) noexcept {
    TraitCache cache;
    return model_asset(actor, cache);
}

struct ActorReader::Known {
    TraitCache traits;
};

ActorReader::ActorReader() : known_(std::make_unique<Known>()) {}
ActorReader::~ActorReader() = default;

ActorKind ActorReader::kind(const model::Actor& actor, bool has_children) {
    return kind_from_traits(actor_traits(actor, known_->traits), has_children);
}

u64 ActorReader::model_asset(const model::Actor& actor) { return ui::model_asset(actor, known_->traits); }

u32 ActorOutline::roots_in_group(ActorKind kind, u32 mesh_group) const noexcept {
    const auto it = roots_per_group_.find(group_key(kind, mesh_group));
    return it == roots_per_group_.end() ? 0 : it->second;
}

namespace {

bool leaves_rows_alone(std::span<const model::SceneDelta> deltas) {
    return std::ranges::all_of(deltas, [](const model::SceneDelta& d) {
        return d.kind == model::DeltaKind::TransformChanged || d.kind == model::DeltaKind::LookChanged;
    });
}

}  // namespace

bool ActorOutline::apply(std::span<const model::SceneDelta> deltas, bool hierarchy_changed, const model::Document& doc,
                         const NameTable& names, const HierarchyModel& hierarchy, const EditorLabels& editor_labels, model::LevelMode mode) {
    if (!hierarchy_changed && entries_.size() == doc.actors.size() && leaves_rows_alone(deltas)) return false;
    rebuild(doc, names, hierarchy, editor_labels, mode);
    return true;
}

namespace {

const EditorLabels& hierarchy_renames(const EditorController& editor) {
    static const EditorLabels none;
    return perf::mutant("b2-labels-ignored") ? none : editor.editor_labels();
}

}  // namespace

void ActorOutline::rebuild_for(const EditorController& editor) {
    const EditorSession& session = editor.session();
    rebuild(session.document(), session.names(), session.hierarchy(), hierarchy_renames(editor), editor.validation().mode());
}

bool ActorOutline::apply_for(const EditorController& editor, std::span<const model::SceneDelta> deltas, bool hierarchy_changed) {
    const model::Document& doc = editor.session().document();
    if (!hierarchy_changed && entries_.size() == doc.actors.size() && leaves_rows_alone(deltas)) return false;
    LabelOutlines&         labels = label_outlines();
    const std::scoped_lock hold(labels.busy);
    *this = labels.of(doc, editor.session().names(), &editor);   // the object names of the same edit use it too
    return true;
}

std::unordered_map<u64, u64> model_families(const model::Document& doc) {
    std::unordered_map<u64, u64>        family;
    std::unordered_map<ResourceId, u64> mesh_names;
    for (const model::Resource& r : doc.resources) {
        if (const auto* edit = std::get_if<model::ModelEditBody>(&r.body)) family.emplace(static_cast<u64>(r.name), static_cast<u64>(edit->base));
        else if (r.kind == model::ResourceKind::Mesh) mesh_names.emplace(r.id, static_cast<u64>(r.name));
    }
    for (const model::Resource& r : doc.resources) {
        const auto* mesh = std::get_if<model::MeshBody>(&r.body);
        if (mesh == nullptr || !mesh->split_root) continue;
        if (const auto root = mesh_names.find(*mesh->split_root); root != mesh_names.end()) family.emplace(static_cast<u64>(r.name), root->second);
    }
    return family;
}

void ActorOutline::rebuild(const model::Document& doc, const NameTable& names,
                           const HierarchyModel& hierarchy, const EditorLabels& editor_labels, model::LevelMode mode) {
    const std::size_t n = doc.actors.size();
    entries_.assign(n, {});
    grouped_roots_.clear();
    roots_per_kind_.fill(0);
    actors_per_kind_.fill(0);
    roots_per_group_.clear();
    group_asset_names_.clear();

    TraitCache traits;
    const std::unordered_map<u64, u64> families = model_families(doc);
    // Mesh groups are numbered per kind in canonical actor order, so two opens of one map agree.
    std::unordered_map<u64, u32> group_of_asset;   // (kind << 56) ^ asset -> group
    std::array<u32, kActorKindCount> groups_per_kind{};
    // An engine name's words are worked out once; the copies of one object share them.
    std::unordered_map<std::string, std::string> plain_names;
    std::unordered_map<u64, std::string>         group_names;   // group_key -> what its members are called
    u32                                          unnamed_assets = 0;
    struct Unnamed {
        u32              actor{}, traits{};
        std::vector<u64> scripts;
    };
    std::vector<u64>     own_number(n);   // 0: numbered below, among the alike ones
    std::vector<Unnamed> unnamed;   // they take their words from their parts, once every script is counted
    // A reopened map holds its actors in a different array order; nodeids survive the round trip.
    std::vector<u32> canonical(n);
    std::iota(canonical.begin(), canonical.end(), 0u);
    std::stable_sort(canonical.begin(), canonical.end(),
                     [&doc](u32 a, u32 b) { return model::actor_order_less(doc.actors[a], doc.actors[b]); });
    for (const u32 i : canonical) {
        const model::Actor& actor = doc.actors[i];
        OutlineEntry& entry = entries_[i];
        const u32 has = actor_traits(actor, traits);
        entry.kind = kind_from_traits(has, !hierarchy.children(i).empty());
        const auto kind_at = static_cast<std::size_t>(entry.kind);
        ++actors_per_kind_[kind_at];
        if (mesh_kind(entry.kind)) {
            if (u64 asset = model_asset(actor, traits); asset != 0) {
                if (const auto made_from = families.find(asset); made_from != families.end()) asset = made_from->second;
                const auto [it, added] = group_of_asset.try_emplace(asset ^ (static_cast<u64>(kind_at) << 56), 0);
                if (added) {
                    it->second = ++groups_per_kind[kind_at];
                    const std::string_view asset_name = names.lookup(asset);
                    if (!asset_name.empty()) group_asset_names_.emplace(group_key(entry.kind, it->second), asset_name);
                    group_names.emplace(group_key(entry.kind, it->second),
                                        asset_name.empty() ? "Prop " + std::to_string(++unnamed_assets) : plain_object_name(asset_name));
                }
                entry.mesh_group = it->second;
                if (const auto named = group_asset_names_.find(group_key(entry.kind, entry.mesh_group));
                    named != group_asset_names_.end()) {
                    entry.asset_name = named->second;
                    entry.game_name = named->second;
                }
            }
        }
        if (const auto label = editor_labels.find(static_cast<u64>(actor.nodeid)); label != editor_labels.end()) {
            entry.label = label->second;
            entry.renamed = true;
        } else if (const RecoveredName name = recovered_name(actor, names); !name.text.empty()) {
            const auto [words, added] = plain_names.try_emplace(name.text);
            if (added) words->second = plain_name(name, names);
            entry.label = words->second;
            entry.recovered = true;
            if (name.source == LabelSource::Authored) own_number[i] = own_name_number(actor.name, names);
        } else if (entry.mesh_group != 0) {
            entry.label = group_names[group_key(entry.kind, entry.mesh_group)];
        } else {
            Unnamed& u = unnamed.emplace_back(Unnamed{i, has, {}});
            if ((has & kScript) != 0) part_assets(actor, traits, kScript, "scriptasset", u.scripts);
        }
    }
    std::unordered_map<u64, u32> script_uses;
    for (const Unnamed& u : unnamed)
        for (const u64 script : u.scripts) ++script_uses[script];
    std::map<std::tuple<std::string_view, ActorKind, u32>, std::string> part_names;   // copies share their words
    for (const Unnamed& u : unnamed) {
        OutlineEntry&          entry = entries_[u.actor];
        const std::string_view game_name = part_game_name(doc.actors[u.actor], entry.kind, u.traits, names, traits, u.scripts, script_uses);
        const auto [words, added] = part_names.try_emplace({game_name, entry.kind, u.traits});
        if (added) words->second = part_words(game_name, entry.kind, u.traits);
        entry.label = words->second;
        entry.game_name = game_name;
    }

    // Spawns and goals read by what they are for: "Blue spawn 3", "Orange goal".
    const std::unordered_map<u32, std::string> gameplay = gameplay_labels(doc, entries_, mode);
    for (const auto& [actor, label] : gameplay) {
        const u32 i = hierarchy.index_of(static_cast<ActorId>(actor));
        if (i < n && !entries_[i].renamed && !entries_[i].recovered) entries_[i].label = label;
    }

    const auto numbered = [](const std::string& label, u64 number) {
        const bool ends_in_number = !label.empty() && std::isdigit(static_cast<unsigned char>(label.back())) != 0;
        return label + (ends_in_number ? " (" + std::to_string(number) + ")" : " " + std::to_string(number));
    };
    // The user's own objects keep the number they were made with, unless two kinds of name read alike.
    std::unordered_set<std::string> own_labels;
    for (const u32 i : canonical) {
        if (own_number[i] == 0 || entries_[i].renamed) continue;
        std::string label = own_number[i] == 1 ? entries_[i].label : numbered(entries_[i].label, own_number[i]);
        for (u64 next = 2; !own_labels.insert(label).second; ++next) label = numbered(entries_[i].label, next);
        entries_[i].label = std::move(label);
    }

    // Alike ones are numbered over the whole level, so every row reads distinctly: "Blue diamond 12", and "Prop 4 (2)"
    // where the name ends in a number itself. A name nobody shares takes no number.
    struct Uses {
        u32 all{}, next{};
    };
    std::unordered_map<std::string, Uses> uses;
    for (const OutlineEntry& entry : entries_) ++uses[entry.label].all;
    for (const u32 i : canonical) {
        OutlineEntry& entry = entries_[i];
        if (entry.renamed || own_number[i] != 0) continue;
        Uses& alike = uses.find(entry.label)->second;
        if (alike.all < 2) continue;
        entry.label = numbered(entry.label, ++alike.next);
    }

    const std::span<const u32> roots = hierarchy.roots();
    grouped_roots_.assign(roots.begin(), roots.end());
    for (u32 root : grouped_roots_) {
        const OutlineEntry& entry = entries_[root];
        ++roots_per_kind_[static_cast<std::size_t>(entry.kind)];
        ++roots_per_group_[group_key(entry.kind, entry.mesh_group)];
    }
    std::stable_sort(grouped_roots_.begin(), grouped_roots_.end(), [this](u32 a, u32 b) {
        const OutlineEntry& x = entries_[a];
        const OutlineEntry& y = entries_[b];
        if (x.kind != y.kind) return x.kind < y.kind;
        if (x.mesh_group != y.mesh_group) return x.mesh_group < y.mesh_group;
        const bool x_named = x.recovered || x.renamed;
        const bool y_named = y.recovered || y.renamed;
        if (x_named != y_named) return x_named;
        return x_named && x.label < y.label;   // generated labels keep canonical = ordinal order
    });
}

std::string_view ActorOutline::group_asset_name(ActorKind kind, u32 mesh_group) const noexcept {
    const auto it = group_asset_names_.find(group_key(kind, mesh_group));
    return it == group_asset_names_.end() ? std::string_view{} : std::string_view(it->second);
}

u64 folder_key(ActorKind kind, u32 mesh_group) noexcept {
    return (u64{1} << 40) | group_key(kind, mesh_group);
}

bool contains_ignore_case(std::string_view haystack, std::string_view needle) noexcept {
    if (needle.empty()) return true;
    const auto lower = [](char c) {
        return static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    };
    const auto it = std::search(haystack.begin(), haystack.end(), needle.begin(), needle.end(),
                                [&](char a, char b) { return lower(a) == lower(b); });
    return it != haystack.end();
}

void flatten_outline(const ActorOutline& outline, const HierarchyModel& hierarchy,
                     const model::Document& doc, const OutlineView& view, std::vector<OutlineRow>& out) {
    out.clear();
    if (outline.size() != doc.actors.size()) return;

    if (view.filtering()) {
        std::vector<u32> pending;
        for (u32 root : outline.grouped_roots()) {
            // Search every actor, not just roots: walk each root's subtree in tree order.
            pending.assign(1, root);
            while (!pending.empty()) {
                const u32 at = pending.back();
                pending.pop_back();
                const OutlineEntry& entry = outline[at];
                const bool kind_shown = (view.hidden_kinds & (1u << static_cast<u32>(entry.kind))) == 0;
                if (kind_shown && (contains_ignore_case(entry.label, view.search)
                                   || contains_ignore_case(entry.asset_name, view.search)
                                   || contains_ignore_case(actor_kind_name(entry.kind), view.search))) {
                    out.push_back({OutlineRow::Type::Actor, 0, entry.kind, at,
                                   static_cast<u32>(hierarchy.children(at).size())});
                }
                const std::span<const u32> children = hierarchy.children(at);
                pending.insert(pending.end(), children.rbegin(), children.rend());
            }
        }
        return;
    }

    std::vector<std::pair<u32, u8>> pending;   // actor index, depth
    const auto push_subtree = [&](u32 root, u8 depth) {
        pending.assign(1, {root, depth});
        while (!pending.empty()) {
            const auto [at, at_depth] = pending.back();
            pending.pop_back();
            const std::span<const u32> children = hierarchy.children(at);
            out.push_back({OutlineRow::Type::Actor, at_depth, outline[at].kind, at,
                           static_cast<u32>(children.size())});
            if (children.empty() || !view.open_actors.contains(static_cast<u32>(doc.actors[at].id))) continue;
            const u8 child_depth = at_depth == 255 ? at_depth : static_cast<u8>(at_depth + 1);
            for (auto it = children.rbegin(); it != children.rend(); ++it) pending.push_back({*it, child_depth});
        }
    };

    if (!view.group_by_kind) {
        for (u32 root : hierarchy.roots()) push_subtree(root, 0);
        return;
    }

    const std::span<const u32> roots = outline.grouped_roots();
    std::size_t i = 0;
    while (i < roots.size()) {
        const ActorKind kind = outline[roots[i]].kind;
        std::size_t kind_end = i;
        while (kind_end < roots.size() && outline[roots[kind_end]].kind == kind) ++kind_end;
        out.push_back({OutlineRow::Type::KindFolder, 0, kind, 0, outline.roots_of_kind(kind)});
        if (!view.open_folders.contains(folder_key(kind, 0))) {
            i = kind_end;
            continue;
        }
        while (i < kind_end) {
            const u32 group = outline[roots[i]].mesh_group;
            const u32 in_group = outline.roots_in_group(kind, group);
            if (group == 0 || in_group < 2 || in_group == outline.roots_of_kind(kind)) {
                push_subtree(roots[i++], 1);
                continue;
            }
            out.push_back({OutlineRow::Type::MeshFolder, 1, kind, group, in_group});
            const bool open = view.open_folders.contains(folder_key(kind, group));
            for (const std::size_t group_end = i + in_group; i < group_end; ++i) {
                if (open) push_subtree(roots[i], 2);
            }
        }
    }
}

std::string component_display_name(const model::ComponentInstance& comp) {
    if (comp.system == codecs::actor_extras_system()) return "Actor Columns";
    if (const inspect::ComponentEditor* editor = inspect::editor_for(comp.system)) return std::string(editor->title);
    const registry::CrLayout* layout = registry::cr_layout_for_system(comp.system);
    if (layout == nullptr) return "Unknown Component";
    std::string_view type = layout->type_name;
    for (std::string_view suffix : {"Win10", "CR"}) {
        if (type.ends_with(suffix)) type.remove_suffix(suffix.size());
    }
    if (type.starts_with("C")) type.remove_prefix(1);
    for (std::string_view prefix : {"R15", "R14"}) {
        if (type.starts_with(prefix)) type.remove_prefix(prefix.size());
    }
    // A space before each word: "StaticInstanceModel" -> "Static Instance Model", "LODRegion" ->
    // "LOD Region" (an acronym ends where an upper-case letter is followed by a lower-case one).
    std::string spaced;
    for (std::size_t i = 0; i < type.size(); ++i) {
        const auto upper = [&](std::size_t at) { return std::isupper(static_cast<unsigned char>(type[at])) != 0; };
        if (i > 0 && upper(i) && (!upper(i - 1) || (i + 1 < type.size() && !upper(i + 1)))) spaced += ' ';
        spaced += type[i];
    }
    return spaced;
}

namespace {
constexpr f32 kDegrees = 57.2957795130823208768f;
}

// The YXZ pair from three.js (Euler.setFromRotationMatrix / Quaternion.setFromEuler, order 'YXZ').
Vec3 euler_degrees_of(const Quat& q) noexcept {
    const f32 m11 = 1.f - 2.f * (q.y * q.y + q.z * q.z);
    const f32 m13 = 2.f * (q.x * q.z + q.w * q.y);
    const f32 m21 = 2.f * (q.x * q.y + q.w * q.z);
    const f32 m22 = 1.f - 2.f * (q.x * q.x + q.z * q.z);
    const f32 m23 = 2.f * (q.y * q.z - q.w * q.x);
    const f32 m31 = 2.f * (q.x * q.z - q.w * q.y);
    const f32 m33 = 1.f - 2.f * (q.x * q.x + q.y * q.y);
    Vec3 e{};
    e.x = std::asin(-std::clamp(m23, -1.f, 1.f));
    if (std::fabs(m23) < 0.9999999f) {
        e.y = std::atan2(m13, m33);
        e.z = std::atan2(m21, m22);
    } else {
        e.y = std::atan2(-m31, m11);
        e.z = 0.f;
    }
    return {e.x * kDegrees, e.y * kDegrees, e.z * kDegrees};
}

Quat quat_from_euler_degrees(const Vec3& degrees) noexcept {
    const f32 c1 = std::cos(degrees.x / kDegrees * 0.5f), s1 = std::sin(degrees.x / kDegrees * 0.5f);
    const f32 c2 = std::cos(degrees.y / kDegrees * 0.5f), s2 = std::sin(degrees.y / kDegrees * 0.5f);
    const f32 c3 = std::cos(degrees.z / kDegrees * 0.5f), s3 = std::sin(degrees.z / kDegrees * 0.5f);
    Quat q{};
    q.x = s1 * c2 * c3 + c1 * s2 * s3;
    q.y = c1 * s2 * c3 - s1 * c2 * s3;
    q.z = c1 * c2 * s3 - s1 * s2 * c3;
    q.w = c1 * c2 * c3 + s1 * s2 * s3;
    return q;
}

// ─────────────────────────────────────────────────────────────────────────────
// Values
// ─────────────────────────────────────────────────────────────────────────────
std::string format_value(const model::FieldValue& value, const NameTable& names) {
    switch (value.kind) {
        case ValueKind::U32: return std::to_string(std::get<u32>(value.v));
        case ValueKind::I32: return std::to_string(std::get<i32>(value.v));
        case ValueKind::F32: return f32_text(std::get<f32>(value.v));
        // A U64 value is a number unless its field is marked as holding an id (FWR-86).
        case ValueKind::U64: return std::to_string(std::get<u64>(value.v));
        case ValueKind::Sym: return symbol_text(static_cast<u64>(std::get<Symbol64>(value.v)), names);
        case ValueKind::Vec3: {
            const Vec3 v = std::get<Vec3>(value.v);
            return f32_text(v.x) + ", " + f32_text(v.y) + ", " + f32_text(v.z);
        }
        case ValueKind::Quat: {
            const Quat q = std::get<Quat>(value.v);
            return f32_text(q.x) + ", " + f32_text(q.y) + ", " + f32_text(q.z) + ", " + f32_text(q.w);
        }
        case ValueKind::Bytes: {
            const auto& raw = std::get<std::vector<u8>>(value.v);
            return std::to_string(raw.size()) + " raw bytes";
        }
        case ValueKind::Ref: return "resource #" + std::to_string(static_cast<u32>(std::get<ResourceId>(value.v)));
    }
    return {};
}

bool value_is_editable(ValueKind kind) noexcept {
    switch (kind) {
        case ValueKind::U32:
        case ValueKind::I32:
        case ValueKind::F32:
        case ValueKind::U64:
        case ValueKind::Sym:
        case ValueKind::Vec3:
        case ValueKind::Quat: return true;
        case ValueKind::Bytes:
        case ValueKind::Ref: return false;
    }
    return false;
}

namespace {

// Reads exactly `count` floats separated by commas or spaces, and refuses trailing junk. A field is
// not partially assigned: either the whole vector parses or nothing is written.
bool parse_floats(const std::string& text, f32* out, std::size_t count) {
    const char* at = text.c_str();
    for (std::size_t i = 0; i < count; ++i) {
        while (*at == ' ' || *at == '\t' || *at == ',') ++at;
        char* end = nullptr;
        const float v = std::strtof(at, &end);
        if (end == at) return false;
        out[i] = v;
        at = end;
    }
    while (*at == ' ' || *at == '\t' || *at == ',') ++at;
    return *at == '\0';
}

bool parse_u64(const std::string& text, u64& out) {
    const char* at = text.c_str();
    while (*at == ' ') ++at;
    const int base = (at[0] == '0' && (at[1] == 'x' || at[1] == 'X')) ? 16 : 10;
    if (base == 16) at += 2;
    char* end = nullptr;
    const unsigned long long v = std::strtoull(at, &end, base);
    if (end == at) return false;
    while (*end == ' ') ++end;
    if (*end != '\0') return false;
    out = static_cast<u64>(v);
    return true;
}

// A name is tried first, so a name made of digits still reads back as itself. It is accepted only when a source
// already holds its hash: a typo is refused, not turned into a valid-looking reference to nothing.
bool parse_symbol(const std::string& text, const NameTable* names, u64& out) {
    if (!perf::mutant("ux2-sym-hex-only")) {
        const std::string_view typed = text;
        if (names != nullptr) {
            for (const std::string_view name : {typed, typed.starts_with('~') ? typed.substr(1) : std::string_view{}}) {
                if (name.empty()) continue;
                const u64 hash = static_cast<u64>(rad_hash(name));
                if (names->knows(hash)) {
                    out = hash;
                    return true;
                }
            }
        }
        if (const std::optional<u64> handle = resolve_unnamed(typed)) {
            out = *handle;
            return true;
        }
    }
    return parse_u64(text, out);
}

}  // namespace

bool parse_value(ValueKind kind, const std::string& text, model::FieldValue& out, const NameTable* names) {
    model::FieldValue parsed;
    parsed.kind = kind;
    switch (kind) {
        case ValueKind::U32: {
            u64 v = 0;
            if (!parse_u64(text, v) || v > 0xFFFFFFFFull) return false;
            parsed.v = static_cast<u32>(v);
            break;
        }
        case ValueKind::I32: {
            const char* at = text.c_str();
            char* end = nullptr;
            const long long v = std::strtoll(at, &end, 10);
            if (end == at || *end != '\0') return false;
            if (v < -2147483648LL || v > 2147483647LL) return false;
            parsed.v = static_cast<i32>(v);
            break;
        }
        case ValueKind::F32: {
            f32 v = 0.f;
            if (!parse_floats(text, &v, 1)) return false;
            parsed.v = v;
            break;
        }
        case ValueKind::U64: {
            u64 v = 0;
            if (!parse_u64(text, v)) return false;
            parsed.v = v;
            break;
        }
        case ValueKind::Sym: {
            u64 v = 0;
            if (!parse_symbol(text, names, v)) return false;
            parsed.v = static_cast<Symbol64>(v);
            break;
        }
        case ValueKind::Vec3: {
            f32 v[3]{};
            if (!parse_floats(text, v, 3)) return false;
            parsed.v = Vec3{v[0], v[1], v[2]};
            break;
        }
        case ValueKind::Quat: {
            f32 v[4]{};
            if (!parse_floats(text, v, 4)) return false;
            parsed.v = Quat{v[0], v[1], v[2], v[3]};
            break;
        }
        case ValueKind::Bytes:
        case ValueKind::Ref: return false;
    }
    out = std::move(parsed);
    return true;
}

std::string format_trs(const Trs& trs) {
    return f32_text(trs.pos.x) + ", " + f32_text(trs.pos.y) + ", " + f32_text(trs.pos.z);
}

bool parse_vec3(const std::string& text, Vec3& out) {
    f32 v[3]{};
    if (!parse_floats(text, v, 3)) return false;
    out = Vec3{v[0], v[1], v[2]};
    return true;
}

// ─────────────────────────────────────────────────────────────────────────────
// The property grid
// ─────────────────────────────────────────────────────────────────────────────
std::vector<InspectorRow> inspect_actor(const model::Actor& actor, const NameTable& names) {
    std::vector<InspectorRow> rows;
    rows.push_back({RowKind::Header, "Actor", actor_label(actor, names), FieldId{},
                    ValueKind::U32, false, true});
    rows.push_back({RowKind::Field, "nodeid", shown_symbol(static_cast<u64>(actor.nodeid)), FieldId{},
                    ValueKind::U64, false, true, true});
    rows.push_back({RowKind::Transform, "position",
                    f32_text(actor.transform.pos.x) + ", " + f32_text(actor.transform.pos.y) + ", "
                        + f32_text(actor.transform.pos.z),
                    FieldId{}, ValueKind::Vec3, true, true});
    rows.push_back({RowKind::Field, "rotation",
                    f32_text(actor.transform.rot.x) + ", " + f32_text(actor.transform.rot.y) + ", "
                        + f32_text(actor.transform.rot.z) + ", " + f32_text(actor.transform.rot.w),
                    FieldId{}, ValueKind::Quat, false, true});
    rows.push_back({RowKind::Field, "scale",
                    f32_text(actor.transform.scale.x) + ", " + f32_text(actor.transform.scale.y)
                        + ", " + f32_text(actor.transform.scale.z),
                    FieldId{}, ValueKind::Vec3, false, true});
    rows.push_back({RowKind::Field, "components", std::to_string(actor.components.size()), FieldId{},
                    ValueKind::U32, false, true});
    return rows;
}

std::vector<InspectorRow> inspect_component(const model::ComponentInstance& comp,
                                            const NameTable& names) {
    std::vector<InspectorRow> rows;
    rows.push_back({RowKind::Header, "Component", component_label(comp, names), FieldId{},
                    ValueKind::U32, false, true});
    const std::vector<std::string> tail_labels = model::NestedAccess::labels(comp);
    const u32 tail_base = static_cast<u32>(registry::kFieldNestedBase);
    for (const auto& entry : model::fields_in_canonical_order(comp)) {
        const u32 id = static_cast<u32>(entry.first);
        const std::string_view name = id >= tail_base && id - tail_base < tail_labels.size()
                                          ? std::string_view(tail_labels[id - tail_base])
                                          : field_name_of(comp, entry.first);
        InspectorRow row;
        row.kind = RowKind::Field;
        row.field = entry.first;
        row.value_kind = entry.second->kind;
        row.named = !name.empty();
        row.label = row.named ? std::string(name)
                              : "field " + std::to_string(static_cast<u32>(entry.first));
        const u64* held_symbol = registry::field_holds_symbol(entry.first) ? std::get_if<u64>(&entry.second->v) : nullptr;
        row.value = held_symbol != nullptr ? symbol_text(*held_symbol, names) : format_value(*entry.second, names);
        // The editor-only collision fields are edited through the Inspector's Collision section,
        // which offers only the values the export understands.
        row.editable = value_is_editable(entry.second->kind) && entry.first != registry::kFieldCopiedFrom
                    && entry.first != registry::kFieldParkedGrab && entry.first != registry::kFieldParkedScript
                    && entry.first != registry::kFieldCosmeticSlots && entry.first != registry::kFieldCustomizationEdits
                    && !codecs::is_collision_field(entry.first);
        rows.push_back(std::move(row));
    }
    return rows;
}

LayoutBadge layout_badge(const model::ComponentInstance& comp) {
    LayoutBadge badge;
    const registry::CrLayout* layout = registry::cr_layout_for_system(comp.system);
    if (layout == nullptr) {
        if (comp.system == codecs::actor_extras_system()) {
            badge.type_name = "CActorDataResourceWin10";
            badge.spec = "SR-FMT-ACTORDATA";
            badge.locked = true;
        }
        return badge;
    }
    badge.type_name = std::string(layout->type_name);
    badge.spec = std::string(layout->spec_name);
    if (const std::optional<SpecId> id = registry::spec_by_name(layout->spec_name)) {
        badge.locked = registry::state(*id) == registry::SpecState::Locked;
    }
    return badge;
}

// ─────────────────────────────────────────────────────────────────────────────
// The level's look
// ─────────────────────────────────────────────────────────────────────────────
namespace {

using render::LookConstants;

model::FieldValue as_f32(f32 v) {
    model::FieldValue out;
    out.kind = ValueKind::F32;
    out.v = v;
    return out;
}
model::FieldValue as_u32(u32 v) {
    model::FieldValue out;
    out.kind = ValueKind::U32;
    out.v = v;
    return out;
}
model::FieldValue as_u64(u64 v) {
    model::FieldValue out;
    out.kind = ValueKind::U64;
    out.v = v;
    return out;
}
// Every stock level stores all ones in a look asset reference that names no asset.
constexpr u64              kNoLookAsset = ~0ull;
constexpr std::string_view kNoLookAssetText = "None";
model::FieldValue as_sym(u64 v) {
    model::FieldValue out;
    out.kind = ValueKind::Sym;
    out.v = static_cast<Symbol64>(v);
    return out;
}
model::FieldValue as_rgb(f32 r, f32 g, f32 b) {
    model::FieldValue out;
    out.kind = ValueKind::Vec3;
    out.v = Vec3{r, g, b};
    return out;
}

f32  f32_of(const model::FieldValue& v) { return std::get<f32>(v.v); }
u32  u32_of(const model::FieldValue& v) { return std::get<u32>(v.v); }
u64  u64_of(const model::FieldValue& v) { return std::get<u64>(v.v); }
u64  sym_of(const model::FieldValue& v) { return static_cast<u64>(std::get<Symbol64>(v.v)); }
Vec3 vec3_of(const model::FieldValue& v) { return std::get<Vec3>(v.v); }

using L = LookConstants;

// ★ ONE ROW PER FIELD `look_constants` DECODES, ADDRESSED THROUGH THE STRUCT AND NEVER THROUGH AN
//   OFFSET. That is what keeps this table from becoming a second copy of the layout: it can be
//   wrong about which fields exist — which a test can measure, by perturbing every row and asking
//   which bytes moved — but it cannot be wrong about where one lives, because it does not say.
struct LookRow {
    const char*       label;
    ValueKind         kind;
    model::FieldValue (*get)(const L&);
    void              (*set)(L&, const model::FieldValue&);
};

const LookRow kLookRows[] = {
    {"ambient.tint", ValueKind::Vec3,
     [](const L& c) { return as_rgb(c.ambient.tint.r, c.ambient.tint.g, c.ambient.tint.b); },
     [](L& c, const model::FieldValue& v) { const Vec3 a = vec3_of(v); c.ambient.tint = {a.x, a.y, a.z}; }},
    {"ambient.intensity", ValueKind::F32,
     [](const L& c) { return as_f32(c.ambient.intensity); },
     [](L& c, const model::FieldValue& v) { c.ambient.intensity = f32_of(v); }},
    {"ambient.specular_tint", ValueKind::Vec3,
     [](const L& c) { return as_rgb(c.ambient.specular_tint.r, c.ambient.specular_tint.g, c.ambient.specular_tint.b); },
     [](L& c, const model::FieldValue& v) { const Vec3 a = vec3_of(v); c.ambient.specular_tint = {a.x, a.y, a.z}; }},
    {"ambient.specular_intensity", ValueKind::F32,
     [](const L& c) { return as_f32(c.ambient.specular_intensity); },
     [](L& c, const model::FieldValue& v) { c.ambient.specular_intensity = f32_of(v); }},
    {"ambient.irradiance_tint", ValueKind::Vec3,
     [](const L& c) { return as_rgb(c.ambient.irradiance_tint.r, c.ambient.irradiance_tint.g, c.ambient.irradiance_tint.b); },
     [](L& c, const model::FieldValue& v) { const Vec3 a = vec3_of(v); c.ambient.irradiance_tint = {a.x, a.y, a.z}; }},
    {"ambient.irradiance_intensity", ValueKind::F32,
     [](const L& c) { return as_f32(c.ambient.irradiance_intensity); },
     [](L& c, const model::FieldValue& v) { c.ambient.irradiance_intensity = f32_of(v); }},
    {"ambient.sg_rough_cutoff", ValueKind::F32,
     [](const L& c) { return as_f32(c.ambient.sg_rough_cutoff); },
     [](L& c, const model::FieldValue& v) { c.ambient.sg_rough_cutoff = f32_of(v); }},
    {"ambient.cubemap_offset", ValueKind::F32,
     [](const L& c) { return as_f32(c.ambient.cubemap_offset); },
     [](L& c, const model::FieldValue& v) { c.ambient.cubemap_offset = f32_of(v); }},
    {"ambient.sg_sharpness", ValueKind::F32,
     [](const L& c) { return as_f32(c.ambient.sg_sharpness); },
     [](L& c, const model::FieldValue& v) { c.ambient.sg_sharpness = f32_of(v); }},
    {"ambient.sg_ambient_spec", ValueKind::F32,
     [](const L& c) { return as_f32(c.ambient.sg_ambient_spec); },
     [](L& c, const model::FieldValue& v) { c.ambient.sg_ambient_spec = f32_of(v); }},
    {"ambient.ggx_irradiance", ValueKind::F32,
     [](const L& c) { return as_f32(c.ambient.ggx_irradiance); },
     [](L& c, const model::FieldValue& v) { c.ambient.ggx_irradiance = f32_of(v); }},
    {"ambient.cloth_irradiance", ValueKind::F32,
     [](const L& c) { return as_f32(c.ambient.cloth_irradiance); },
     [](L& c, const model::FieldValue& v) { c.ambient.cloth_irradiance = f32_of(v); }},
    {"ambient.skin_irradiance", ValueKind::F32,
     [](const L& c) { return as_f32(c.ambient.skin_irradiance); },
     [](L& c, const model::FieldValue& v) { c.ambient.skin_irradiance = f32_of(v); }},
    {"ambient.hair_irradiance", ValueKind::F32,
     [](const L& c) { return as_f32(c.ambient.hair_irradiance); },
     [](L& c, const model::FieldValue& v) { c.ambient.hair_irradiance = f32_of(v); }},

    {"tone_type", ValueKind::U32,
     [](const L& c) { return as_u32(c.tone_type); },
     [](L& c, const model::FieldValue& v) { c.tone_type = u32_of(v); }},
    {"stored_A", ValueKind::F32,
     [](const L& c) { return as_f32(c.stored_A); },
     [](L& c, const model::FieldValue& v) { c.stored_A = f32_of(v); }},
    {"stored_B", ValueKind::F32,
     [](const L& c) { return as_f32(c.stored_B); },
     [](L& c, const model::FieldValue& v) { c.stored_B = f32_of(v); }},
    {"stored_C", ValueKind::F32,
     [](const L& c) { return as_f32(c.stored_C); },
     [](L& c, const model::FieldValue& v) { c.stored_C = f32_of(v); }},
    {"stored_D", ValueKind::F32,
     [](const L& c) { return as_f32(c.stored_D); },
     [](L& c, const model::FieldValue& v) { c.stored_D = f32_of(v); }},
    {"stored_W", ValueKind::F32,
     [](const L& c) { return as_f32(c.stored_W); },
     [](L& c, const model::FieldValue& v) { c.stored_W = f32_of(v); }},

    {"exposure_gate", ValueKind::U32,
     [](const L& c) { return as_u32(c.exposure_gate); },
     [](L& c, const model::FieldValue& v) { c.exposure_gate = u32_of(v); }},
    {"exposure", ValueKind::F32,
     [](const L& c) { return as_f32(c.exposure); },
     [](L& c, const model::FieldValue& v) { c.exposure = f32_of(v); }},
    {"exposure_offset", ValueKind::F32,
     [](const L& c) { return as_f32(c.exposure_offset); },
     [](L& c, const model::FieldValue& v) { c.exposure_offset = f32_of(v); }},

    {"bloom_magnitude", ValueKind::F32,
     [](const L& c) { return as_f32(c.bloom_magnitude); },
     [](L& c, const model::FieldValue& v) { c.bloom_magnitude = f32_of(v); }},
    {"bloom_exposure", ValueKind::F32,
     [](const L& c) { return as_f32(c.bloom_exposure); },
     [](L& c, const model::FieldValue& v) { c.bloom_exposure = f32_of(v); }},
    {"bloom_spread", ValueKind::F32,
     [](const L& c) { return as_f32(c.bloom_spread); },
     [](L& c, const model::FieldValue& v) { c.bloom_spread = f32_of(v); }},

    {"fog.color", ValueKind::Vec3,
     [](const L& c) { return as_rgb(c.fog.color.r, c.fog.color.g, c.fog.color.b); },
     [](L& c, const model::FieldValue& v) { const Vec3 a = vec3_of(v); c.fog.color = {a.x, a.y, a.z}; }},
    {"fog.color_alpha", ValueKind::F32,
     [](const L& c) { return as_f32(c.fog.color_alpha); },
     [](L& c, const model::FieldValue& v) { c.fog.color_alpha = f32_of(v); }},
    {"fog.intensity", ValueKind::F32,
     [](const L& c) { return as_f32(c.fog.intensity); },
     [](L& c, const model::FieldValue& v) { c.fog.intensity = f32_of(v); }},
    {"fog.start_depth", ValueKind::F32,
     [](const L& c) { return as_f32(c.fog.start_depth); },
     [](L& c, const model::FieldValue& v) { c.fog.start_depth = f32_of(v); }},
    {"fog.end_depth", ValueKind::F32,
     [](const L& c) { return as_f32(c.fog.end_depth); },
     [](L& c, const model::FieldValue& v) { c.fog.end_depth = f32_of(v); }},
    {"fog.start_height", ValueKind::F32,
     [](const L& c) { return as_f32(c.fog.start_height); },
     [](L& c, const model::FieldValue& v) { c.fog.start_height = f32_of(v); }},
    {"fog.end_height", ValueKind::F32,
     [](const L& c) { return as_f32(c.fog.end_height); },
     [](L& c, const model::FieldValue& v) { c.fog.end_height = f32_of(v); }},
    {"fog.start_color", ValueKind::Vec3,
     [](const L& c) { return as_rgb(c.fog.start_color.r, c.fog.start_color.g, c.fog.start_color.b); },
     [](L& c, const model::FieldValue& v) { const Vec3 a = vec3_of(v); c.fog.start_color = {a.x, a.y, a.z}; }},
    {"fog.start_color_alpha", ValueKind::F32,
     [](const L& c) { return as_f32(c.fog.start_color_alpha); },
     [](L& c, const model::FieldValue& v) { c.fog.start_color_alpha = f32_of(v); }},
    {"fog.start_intensity", ValueKind::F32,
     [](const L& c) { return as_f32(c.fog.start_intensity); },
     [](L& c, const model::FieldValue& v) { c.fog.start_intensity = f32_of(v); }},
    {"fog.end_color", ValueKind::Vec3,
     [](const L& c) { return as_rgb(c.fog.end_color.r, c.fog.end_color.g, c.fog.end_color.b); },
     [](L& c, const model::FieldValue& v) { const Vec3 a = vec3_of(v); c.fog.end_color = {a.x, a.y, a.z}; }},
    {"fog.end_color_alpha", ValueKind::F32,
     [](const L& c) { return as_f32(c.fog.end_color_alpha); },
     [](L& c, const model::FieldValue& v) { c.fog.end_color_alpha = f32_of(v); }},
    {"fog.end_intensity", ValueKind::F32,
     [](const L& c) { return as_f32(c.fog.end_intensity); },
     [](L& c, const model::FieldValue& v) { c.fog.end_intensity = f32_of(v); }},
    {"fog.blur_amount", ValueKind::F32,
     [](const L& c) { return as_f32(c.fog.blur_amount); },
     [](L& c, const model::FieldValue& v) { c.fog.blur_amount = f32_of(v); }},
    {"fog.density", ValueKind::F32,
     [](const L& c) { return as_f32(c.fog.density); },
     [](L& c, const model::FieldValue& v) { c.fog.density = f32_of(v); }},
    {"fog.flags", ValueKind::U32,
     [](const L& c) { return as_u32(c.fog.flags); },
     [](L& c, const model::FieldValue& v) { c.fog.flags = u32_of(v); }},
    {"fog.ramp_asset", ValueKind::Sym,
     [](const L& c) { return as_sym(c.fog.ramp_asset); },
     [](L& c, const model::FieldValue& v) { c.fog.ramp_asset = sym_of(v); }},
    {"fog.height_ramp_asset", ValueKind::Sym,
     [](const L& c) { return as_sym(c.fog.height_ramp_asset); },
     [](L& c, const model::FieldValue& v) { c.fog.height_ramp_asset = sym_of(v); }},

    {"screen_tint", ValueKind::Vec3,
     [](const L& c) { return as_rgb(c.screen_tint.r, c.screen_tint.g, c.screen_tint.b); },
     [](L& c, const model::FieldValue& v) { const Vec3 a = vec3_of(v); c.screen_tint = {a.x, a.y, a.z}; }},
    {"screen_tint_intensity", ValueKind::F32,
     [](const L& c) { return as_f32(c.screen_tint_intensity); },
     [](L& c, const model::FieldValue& v) { c.screen_tint_intensity = f32_of(v); }},
    {"screen_tint_flags", ValueKind::U32,
     [](const L& c) { return as_u32(c.screen_tint_flags); },
     [](L& c, const model::FieldValue& v) { c.screen_tint_flags = u32_of(v); }},
    {"saturation", ValueKind::F32,
     [](const L& c) { return as_f32(c.saturation); },
     [](L& c, const model::FieldValue& v) { c.saturation = f32_of(v); }},
    {"saturation_level0", ValueKind::F32,
     [](const L& c) { return as_f32(c.saturation_levels[0]); },
     [](L& c, const model::FieldValue& v) { c.saturation_levels[0] = f32_of(v); }},
    {"saturation_level1", ValueKind::F32,
     [](const L& c) { return as_f32(c.saturation_levels[1]); },
     [](L& c, const model::FieldValue& v) { c.saturation_levels[1] = f32_of(v); }},
    {"saturation_level2", ValueKind::F32,
     [](const L& c) { return as_f32(c.saturation_levels[2]); },
     [](L& c, const model::FieldValue& v) { c.saturation_levels[2] = f32_of(v); }},

    {"color_offset_low", ValueKind::Vec3,
     [](const L& c) { return as_rgb(c.color_offset_low.r, c.color_offset_low.g, c.color_offset_low.b); },
     [](L& c, const model::FieldValue& v) { const Vec3 a = vec3_of(v); c.color_offset_low = {a.x, a.y, a.z}; }},
    {"color_offset_mid", ValueKind::Vec3,
     [](const L& c) { return as_rgb(c.color_offset_mid.r, c.color_offset_mid.g, c.color_offset_mid.b); },
     [](L& c, const model::FieldValue& v) { const Vec3 a = vec3_of(v); c.color_offset_mid = {a.x, a.y, a.z}; }},
    {"color_offset_high", ValueKind::Vec3,
     [](const L& c) { return as_rgb(c.color_offset_high.r, c.color_offset_high.g, c.color_offset_high.b); },
     [](L& c, const model::FieldValue& v) { const Vec3 a = vec3_of(v); c.color_offset_high = {a.x, a.y, a.z}; }},
    {"color_offset_center", ValueKind::F32,
     [](const L& c) { return as_f32(c.color_offset_center); },
     [](L& c, const model::FieldValue& v) { c.color_offset_center = f32_of(v); }},

    // ★ THE STORED VALUES, NOT THE DECODED ONES. Rule (a) says the engine runs the sRGB EOTF on
    //   these three floats before the shader sees them; what the ASSET holds is what an author
    //   edits and what round-trips, so the grid shows and writes the stored numbers.
    {"outline_channel0", ValueKind::Vec3,
     [](const L& c) { return as_rgb(c.outline_channels[0].r, c.outline_channels[0].g, c.outline_channels[0].b); },
     [](L& c, const model::FieldValue& v) { const Vec3 a = vec3_of(v); c.outline_channels[0] = {a.x, a.y, a.z}; }},
    {"outline_channel0.alpha", ValueKind::F32,
     [](const L& c) { return as_f32(c.outline_channel_alpha[0]); },
     [](L& c, const model::FieldValue& v) { c.outline_channel_alpha[0] = f32_of(v); }},
    {"outline_channel1", ValueKind::Vec3,
     [](const L& c) { return as_rgb(c.outline_channels[1].r, c.outline_channels[1].g, c.outline_channels[1].b); },
     [](L& c, const model::FieldValue& v) { const Vec3 a = vec3_of(v); c.outline_channels[1] = {a.x, a.y, a.z}; }},
    {"outline_channel1.alpha", ValueKind::F32,
     [](const L& c) { return as_f32(c.outline_channel_alpha[1]); },
     [](L& c, const model::FieldValue& v) { c.outline_channel_alpha[1] = f32_of(v); }},
    {"outline_channel2", ValueKind::Vec3,
     [](const L& c) { return as_rgb(c.outline_channels[2].r, c.outline_channels[2].g, c.outline_channels[2].b); },
     [](L& c, const model::FieldValue& v) { const Vec3 a = vec3_of(v); c.outline_channels[2] = {a.x, a.y, a.z}; }},
    {"outline_channel2.alpha", ValueKind::F32,
     [](const L& c) { return as_f32(c.outline_channel_alpha[2]); },
     [](L& c, const model::FieldValue& v) { c.outline_channel_alpha[2] = f32_of(v); }},
    {"outline_channel3", ValueKind::Vec3,
     [](const L& c) { return as_rgb(c.outline_channels[3].r, c.outline_channels[3].g, c.outline_channels[3].b); },
     [](L& c, const model::FieldValue& v) { const Vec3 a = vec3_of(v); c.outline_channels[3] = {a.x, a.y, a.z}; }},
    {"outline_channel3.alpha", ValueKind::F32,
     [](const L& c) { return as_f32(c.outline_channel_alpha[3]); },
     [](L& c, const model::FieldValue& v) { c.outline_channel_alpha[3] = f32_of(v); }},

    {"permutation_select", ValueKind::F32,
     [](const L& c) { return as_f32(c.permutation_select); },
     [](L& c, const model::FieldValue& v) { c.permutation_select = f32_of(v); }},
    {"vignette_intensity", ValueKind::F32,
     [](const L& c) { return as_f32(c.vignette_intensity); },
     [](L& c, const model::FieldValue& v) { c.vignette_intensity = f32_of(v); }},
    {"vignette_power", ValueKind::F32,
     [](const L& c) { return as_f32(c.vignette_power); },
     [](L& c, const model::FieldValue& v) { c.vignette_power = f32_of(v); }},
};

const LookRow* look_row(std::string_view label) noexcept {
    for (const LookRow& row : kLookRows) {
        if (label == row.label) return &row;
    }
    return nullptr;
}

std::string look_text(const model::FieldValue& value, const NameTable* names) {
    static const NameTable kNoNames;
    switch (value.kind) {
        case ValueKind::Sym: {
            const u64 asset = static_cast<u64>(std::get<Symbol64>(value.v));
            return asset == kNoLookAsset ? std::string(kNoLookAssetText)
                                         : symbol_text(asset, names != nullptr ? *names : kNoNames);
        }
        case ValueKind::F32: return f32_text(std::get<f32>(value.v));
        case ValueKind::U32: return std::to_string(std::get<u32>(value.v));
        case ValueKind::U64: return std::to_string(std::get<u64>(value.v));
        case ValueKind::Vec3: {
            const Vec3 v = std::get<Vec3>(value.v);
            return f32_text(v.x) + ", " + f32_text(v.y) + ", " + f32_text(v.z);
        }
        default: break;
    }
    return {};
}

// ★★ WHAT THE ENGINE WILL ACTUALLY USE, SHOWN BESIDE WHAT THE ASSET STORES. For tone types 2 and 3
//    the engine OVERWRITES the stored A,B,C,D,W with a preset and ignores the asset — so a user
//    who tunes `stored_C` on a type-2 level is tuning a number the game discards. That is the
//    "editable but discarded" outcome this project ranks worst, and the only place it can be said
//    is here, next to the fields it applies to.
std::string tone_curve_note(const LookConstants& c) {
    const std::optional<render::ToneCurve> curve = render::resolve_tone_curve(c);
    if (!curve.has_value()) {
        return "operator " + std::to_string(c.tone_type)
             + " is not one this build evaluates, so nothing here grades it";
    }
    const std::string curve_text = "A " + f32_text(curve->A) + "  B " + f32_text(curve->B)
                                 + "  C " + f32_text(curve->C) + "  D " + f32_text(curve->D)
                                 + "  W " + f32_text(curve->W);
    return curve->from_preset
               ? curve_text + "   — the ENGINE PRESET; the stored curve below is DISCARDED"
               : curve_text + "   — the stored curve below is what the engine uses";
}

}  // namespace

std::vector<InspectorRow> inspect_look(std::span<const u8> raw, const NameTable* names) {
    std::vector<InspectorRow> rows;
    LookConstants             look;
    std::string               error;
    if (!render::decode_look_constants(raw, look, error)) {
        rows.push_back({RowKind::Header, "Level look", error, FieldId{}, ValueKind::U32, false, true});
        return rows;
    }

    rows.push_back({RowKind::Header, "Level look",
                    "CGFSEffectsResource, " + std::to_string(raw.size()) + " bytes", FieldId{},
                    ValueKind::U32, false, true});
    rows.push_back({RowKind::Header, "(tone curve in effect)", tone_curve_note(look), FieldId{},
                    ValueKind::U32, false, true});
    rows.push_back({RowKind::Header, "(screen tint flags)",
                    std::string("preserve_luminance ") + (look.preserve_luminance() ? "on" : "off")
                        + ",  colour grading "
                        + (look.color_grading_enabled() ? "on" : "off"),
                    FieldId{}, ValueKind::U32, false, true});

    for (const LookRow& row : kLookRows) {
        InspectorRow out;
        out.kind = RowKind::Look;
        out.label = row.label;
        out.value = look_text(row.get(look), names);
        out.value_kind = row.kind;
        out.editable = true;
        out.named = true;
        rows.push_back(std::move(out));
    }
    return rows;
}

bool edit_look(std::span<const u8> raw, std::string_view label, const std::string& text,
               std::vector<u8>& out, std::string& error, const NameTable* names) {
    LookConstants look;
    if (!render::decode_look_constants(raw, look, error)) return false;

    const LookRow* row = look_row(label);
    if (row == nullptr) {
        error = "this build's look inspector has no field named '" + std::string(label) + "'";
        return false;
    }
    model::FieldValue value;
    if (row->kind == ValueKind::Sym && text == kNoLookAssetText) {
        value = as_sym(kNoLookAsset);
    } else if (!parse_value(row->kind, text, value, names)) {
        error = row->kind == ValueKind::Sym ? "'" + text + "' is not the name of an asset this build knows, nor None"
                                            : "'" + text + "' does not parse as this field's type";
        return false;
    }
    row->set(look, value);
    // ★ THE ORIGINAL BYTES GO IN AS WELL AS THE STRUCT, and that is the whole preservation
    //   mechanism: the encoder starts from a copy of them and overwrites only what it maps, so the
    //   1,076 bytes nothing here can name survive an edit by never being written.
    return render::encode_look_constants(look, raw, out, error);
}

}  // namespace echo::ui
