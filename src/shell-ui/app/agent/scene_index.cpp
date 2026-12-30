#include "agent/scene_index.hpp"

#include <algorithm>
#include <unordered_map>
#include <unordered_set>

#include "agent/spatial_math.hpp"

#include <echo/foundation/work_counters.hpp>

namespace echo::agent {

std::shared_ptr<const SceneSnapshot> with_deltas_impl(const SceneSnapshot&, std::span<const model::SceneDelta>,
                                                      const RowSource&, bool ignore_moves);

namespace {

// nodeid is not unique, so rows sort by (nodeid, id): every actor has exactly one place, a rebuild and an
// incremental update agree on it, and an update edits that actor's row rather than a twin sharing its nodeid.
using RowKey = std::pair<u64, u32>;

RowKey row_key(u64 nodeid, ActorId id, bool nodeid_only) noexcept {
    return {nodeid, nodeid_only ? 0u : static_cast<u32>(id)};
}

bool mutant_nodeid_only_key() noexcept { return perf::mutant("snapshot_nodeid_only"); }

constexpr std::size_t kChangeLogDepth = 128;

Regions derive_regions(const std::vector<const ActorRow*>& rows) {
    Regions out;
    std::optional<Aabb> level;
    for (const ActorRow* r : rows) {
        if (r->tags & kTagBackdrop) continue;
        level = level ? merged(*level, r->bounds) : r->bounds;
    }
    Region whole{"level", level.value_or(Aabb{}), false, {}, {}, 1.f, 0.f, 3};
    out.list.push_back(whole);

    std::optional<Aabb> goal[3], spawns[3];
    Vec3                spawn_sum[3]{};
    u32                 spawn_count[3]{};
    for (const ActorRow* r : rows) {
        if (r->team != kTeamBlue && r->team != kTeamOrange) continue;
        if (r->tags & kTagGoal) goal[r->team] = goal[r->team] ? merged(*goal[r->team], r->bounds) : r->bounds;
        if (r->tags & kTagSpawn) {
            spawns[r->team] = spawns[r->team] ? merged(*spawns[r->team], r->bounds) : r->bounds;
            spawn_sum[r->team] = spawn_sum[r->team] + center_of(r->bounds);
            ++spawn_count[r->team];
        }
    }
    std::optional<std::pair<Vec3, Vec3>> anchors;
    if (goal[kTeamBlue] && goal[kTeamOrange]) {
        anchors = {center_of(*goal[kTeamBlue]), center_of(*goal[kTeamOrange])};
    } else if (spawn_count[kTeamBlue] && spawn_count[kTeamOrange]) {
        anchors = {spawn_sum[kTeamBlue] * (1.f / spawn_count[kTeamBlue]), spawn_sum[kTeamOrange] * (1.f / spawn_count[kTeamOrange])};
    }
    if (anchors) {
        Vec3 n = anchors->second - anchors->first;
        n.y = 0.f;
        if (length(n) > 1e-3f) {
            TeamAxis axis{(anchors->first + anchors->second) * 0.5f, normalized(n), length(anchors->second - anchors->first)};
            out.team_axis = axis;
            out.list.push_back({"blue_half", whole.box, true, axis.center, axis.normal, -1.f, 0.f, 2});
            out.list.push_back({"orange_half", whole.box, true, axis.center, axis.normal, 1.f, 0.f, 2});
            out.list.push_back({"mid", whole.box, true, axis.center, axis.normal, 1.f, 0.1f * axis.length, 1});
        } else {
            out.why = "the two team anchors are vertically aligned";
        }
    } else {
        out.why = "no goals or team spawns";
    }
    const Vec3 inflate{2.f, 2.f, 2.f};
    if (spawns[kTeamBlue]) out.list.push_back({"blue_base", {spawns[kTeamBlue]->lo - inflate, spawns[kTeamBlue]->hi + inflate}});
    if (spawns[kTeamOrange]) out.list.push_back({"orange_base", {spawns[kTeamOrange]->lo - inflate, spawns[kTeamOrange]->hi + inflate}});
    if (goal[kTeamBlue]) out.list.push_back({"goal_blue", *goal[kTeamBlue]});
    if (goal[kTeamOrange]) out.list.push_back({"goal_orange", *goal[kTeamOrange]});
    std::unordered_set<std::string> taken;
    for (const Region& r : out.list) taken.insert(r.name);
    for (const ActorRow* r : rows) {
        if (!(r->tags & kTagTrigger)) continue;
        std::string name = r->name.empty() ? r->handle : r->name;
        if (!taken.insert(name).second) name += " (" + r->handle + ")", taken.insert(name);
        out.list.push_back({std::move(name), r->bounds});
    }
    return out;
}

bool same_box(const Aabb& a, const Aabb& b) {
    return a.lo.x == b.lo.x && a.lo.y == b.lo.y && a.lo.z == b.lo.z && a.hi.x == b.hi.x && a.hi.y == b.hi.y && a.hi.z == b.hi.z;
}

// The handle is the row's name for the agent; its nodeid would read as hex.
std::string describe(const ActorRow& r) { return r.handle; }

}  // namespace

std::string_view up_axis_name(u8 up_axis) noexcept {
    constexpr std::string_view names[] = {"+X", "-X", "+Y", "-Y", "+Z", "-Z"};
    return up_axis < 6 ? names[up_axis] : "+Y";
}
std::string_view facing_name(u8 facing) noexcept {
    constexpr std::string_view names[] = {"vertical", "up", "down", "mixed"};
    return facing < 4 ? names[facing] : "mixed";
}
std::string_view team_name(u8 team) noexcept { return team == kTeamBlue ? "blue" : team == kTeamOrange ? "orange" : "none"; }

bool Region::contains(Vec3 p) const noexcept {
    if (!agent::contains(box, p)) return false;
    if (!has_plane) return true;
    const f32 d = dot(p - plane_point, plane_normal);
    if (slab_half > 0.f) return std::fabs(d) <= slab_half;
    return d * plane_sign >= 0.f;
}

std::optional<u16> Regions::find(std::string_view name) const noexcept {
    for (std::size_t i = 0; i < list.size(); ++i)
        if (list[i].name == name) return static_cast<u16>(i);
    return std::nullopt;
}

u16 Regions::primary(Vec3 p) const noexcept {
    for (u8 rank = 0; rank <= 3; ++rank)
        for (std::size_t i = 0; i < list.size(); ++i)
            if (list[i].rank == rank && list[i].contains(p)) return static_cast<u16>(i);
    return kNoRegion;
}

bool operator==(const Regions& a, const Regions& b) {
    if (a.list.size() != b.list.size() || a.team_axis.has_value() != b.team_axis.has_value()) return false;
    for (std::size_t i = 0; i < a.list.size(); ++i) {
        const Region &x = a.list[i], &y = b.list[i];
        if (x.name != y.name || !same_box(x.box, y.box) || x.has_plane != y.has_plane || x.plane_sign != y.plane_sign ||
            x.slab_half != y.slab_half || x.plane_point.x != y.plane_point.x || x.plane_point.z != y.plane_point.z ||
            x.plane_normal.x != y.plane_normal.x || x.plane_normal.z != y.plane_normal.z)
            return false;
    }
    return true;
}

u8 facing_from_bounds(const Aabb& b) noexcept {
    const Vec3 e = b.hi - b.lo;
    if (e.y < 0.25f * std::min(e.x, e.z)) return kFacingUp;
    if (e.x < 0.25f * std::min(e.y, e.z) || e.z < 0.25f * std::min(e.x, e.y)) return kFacingVertical;
    return kFacingMixed;
}

u8 up_axis_of(const Quat& q, bool* tilted) noexcept {
    const Vec3 up = quat_rotate(q, {0.f, 1.f, 0.f});
    if (tilted) *tilted = up.y < std::cos(10.f * kDegToRad);
    const f32 ax = std::fabs(up.x), ay = std::fabs(up.y), az = std::fabs(up.z);
    if (ax >= ay && ax >= az) return up.x >= 0.f ? 0 : 1;
    if (ay >= az) return up.y >= 0.f ? 2 : 3;
    return up.z >= 0.f ? 4 : 5;
}

// ---- AabbBvh

AabbBvh::AabbBvh(std::span<const Aabb> boxes, bool drop_a_leaf) : boxes_(boxes.begin(), boxes.end()) {
    order_.resize(boxes_.size());
    for (u32 i = 0; i < order_.size(); ++i) order_[i] = i;
    if (boxes_.empty()) return;
    nodes_.reserve(boxes_.size() * 2);
    nodes_.push_back({});
    build(0, static_cast<u32>(order_.size()));
    if (drop_a_leaf) {
        for (Node& n : nodes_)
            if (n.count > 0) {
                n.count = 0;
                n.first = 0;
                n.box = Aabb{{INFINITY, INFINITY, INFINITY}, {-INFINITY, -INFINITY, -INFINITY}};
                break;
            }
    }
}

u32 AabbBvh::build(u32 begin, u32 end) {
    struct Job {
        u32 slot, begin, end;
    };
    std::vector<Job> jobs{{0, begin, end}};
    while (!jobs.empty()) {
        const Job job = jobs.back();
        jobs.pop_back();
        Aabb box = boxes_[order_[job.begin]];
        Aabb centres{center_of(box), center_of(box)};
        for (u32 i = job.begin + 1; i < job.end; ++i) {
            box = merged(box, boxes_[order_[i]]);
            const Vec3 c = center_of(boxes_[order_[i]]);
            centres = merged(centres, {c, c});
        }
        nodes_[job.slot].box = box;
        if (job.end - job.begin <= 4) {
            nodes_[job.slot].first = job.begin;
            nodes_[job.slot].count = job.end - job.begin;
            continue;
        }
        const Vec3 extent = centres.hi - centres.lo;
        const int  axis = extent.x >= extent.y && extent.x >= extent.z ? 0 : extent.y >= extent.z ? 1 : 2;
        const u32  mid = job.begin + (job.end - job.begin) / 2;
        std::nth_element(order_.begin() + job.begin, order_.begin() + mid, order_.begin() + job.end, [&](u32 a, u32 b) {
            return axis_of(center_of(boxes_[a]), axis) < axis_of(center_of(boxes_[b]), axis);
        });
        const u32 left = static_cast<u32>(nodes_.size());
        nodes_.push_back({});
        nodes_.push_back({});
        nodes_[job.slot].first = left;
        nodes_[job.slot].count = 0;
        jobs.push_back({left, job.begin, mid});
        jobs.push_back({left + 1, mid, job.end});
    }
    return 0;
}

std::optional<AabbBvh::RayResult> AabbBvh::raycast(Vec3 origin, Vec3 dir, f32 t_max, const std::function<bool(u32)>& skip) const {
    if (nodes_.empty()) return std::nullopt;
    const Vec3               inv = inverse_dir(dir);
    std::optional<RayResult> best;
    f32                      limit = t_max;
    u32                      stack[128];
    u32                      top = 0;
    if (!ray_box(origin, inv, nodes_[0].box, limit)) return std::nullopt;
    stack[top++] = 0;
    while (top) {
        const Node& n = nodes_[stack[--top]];
        if (n.count == 0 && n.first == 0) continue;   // a dropped leaf
        if (n.count) {
            for (u32 i = n.first; i < n.first + n.count; ++i) {
                const u32 item = order_[i];
                if (skip && skip(item)) continue;
                const auto hit = ray_box(origin, inv, boxes_[item], limit);
                // A box around the origin has no entry face: the query point is not a surface of it.
                if (hit && hit->entered()) {
                    limit = hit->t;
                    best = RayResult{item, hit->t, hit->normal};
                }
            }
            continue;
        }
        for (u32 c = n.first; c < n.first + 2; ++c)
            if (ray_box(origin, inv, nodes_[c].box, limit) && top < 128) stack[top++] = c;
    }
    return best;
}

void AabbBvh::overlap(const Aabb& box, std::vector<u32>& out) const {
    if (nodes_.empty()) return;
    std::vector<u32> stack{0};
    while (!stack.empty()) {
        const Node& n = nodes_[stack.back()];
        stack.pop_back();
        if (!overlaps(n.box, box) || (n.count == 0 && n.first == 0)) continue;   // a dropped leaf
        if (n.count) {
            for (u32 i = n.first; i < n.first + n.count; ++i)
                if (overlaps(boxes_[order_[i]], box)) out.push_back(order_[i]);
            continue;
        }
        stack.push_back(n.first);
        stack.push_back(n.first + 1);
    }
}

std::vector<std::pair<u32, f32>> AabbBvh::nearest(Vec3 p, u32 k, const std::function<bool(u32)>& accept) const {
    std::vector<std::pair<u32, f32>> best;   // max-heap on distance
    if (nodes_.empty() || k == 0) return best;
    const auto farther = [](const std::pair<u32, f32>& a, const std::pair<u32, f32>& b) { return a.second < b.second; };
    using Entry = std::pair<f32, u32>;
    std::vector<Entry> open{{distance_sq_to(nodes_[0].box, p), 0}};
    const auto         nearer_first = [](const Entry& a, const Entry& b) { return a.first > b.first; };
    while (!open.empty()) {
        std::pop_heap(open.begin(), open.end(), nearer_first);
        const auto [d2, index] = open.back();
        open.pop_back();
        if (best.size() == k && d2 > best.front().second * best.front().second) break;
        const Node& n = nodes_[index];
        if (n.count == 0 && n.first == 0) continue;   // a dropped leaf
        if (n.count) {
            for (u32 i = n.first; i < n.first + n.count; ++i) {
                const u32 item = order_[i];
                if (accept && !accept(item)) continue;
                const f32 d = std::sqrt(distance_sq_to(boxes_[item], p));
                if (best.size() < k) {
                    best.push_back({item, d});
                    std::push_heap(best.begin(), best.end(), farther);
                } else if (d < best.front().second) {
                    std::pop_heap(best.begin(), best.end(), farther);
                    best.back() = {item, d};
                    std::push_heap(best.begin(), best.end(), farther);
                }
            }
            continue;
        }
        for (u32 c = n.first; c < n.first + 2; ++c) {
            open.push_back({distance_sq_to(nodes_[c].box, p), c});
            std::push_heap(open.begin(), open.end(), nearer_first);
        }
    }
    std::sort(best.begin(), best.end(), [](const auto& a, const auto& b) { return a.second < b.second || (a.second == b.second && a.first < b.first); });
    return best;
}

// ---- SceneSnapshot

const ActorRow& SceneSnapshot::row(u32 index) const {
    const auto it = std::upper_bound(chunk_start_.begin(), chunk_start_.end(), index);
    const std::size_t chunk = static_cast<std::size_t>(it - chunk_start_.begin()) - 1;
    return chunks_[chunk]->rows[index - chunk_start_[chunk]];
}

u32 SceneSnapshot::first_row_at_or_after(RowKey key) const noexcept {
    // Chunk c holds the keys in [front(c), front(c + 1)): the row is in the last chunk whose front is not above
    // `key`, or it is the next chunk's first row, which is the same index.
    const auto it = std::upper_bound(chunk_first_key_.begin(), chunk_first_key_.end(), key);
    if (it == chunk_first_key_.begin()) return 0;
    const std::size_t chunk       = static_cast<std::size_t>(it - chunk_first_key_.begin()) - 1;
    const bool        nodeid_only = mutant_nodeid_only_key();
    const auto&       rows        = chunks_[chunk]->rows;
    const auto at = std::lower_bound(rows.begin(), rows.end(), key,
                                     [&](const ActorRow& r, const RowKey& k) { return row_key(r.nodeid, r.id, nodeid_only) < k; });
    return chunk_start_[chunk] + static_cast<u32>(at - rows.begin());
}

std::optional<u32> SceneSnapshot::find_actor(u64 nodeid, ActorId id) const noexcept {
    const bool   nodeid_only = mutant_nodeid_only_key() || perf::mutant("find_actor_nodeid_only");
    const RowKey key         = row_key(nodeid, id, nodeid_only);
    const u32    at          = first_row_at_or_after(key);
    if (at == count_ || row_key(row(at).nodeid, row(at).id, nodeid_only) != key) return std::nullopt;
    return at;
}

std::pair<u32, u32> SceneSnapshot::nodeid_rows(u64 nodeid) const noexcept {
    const u32 first = first_row_at_or_after(row_key(nodeid, ActorId{}, true));
    u32       end   = first;
    while (end < count_ && row(end).nodeid == nodeid) ++end;
    return {first, end};
}

std::optional<u32> SceneSnapshot::find_handle(std::string_view handle) const noexcept {
    u32 index = 0;
    for (const ActorRow& r : rows()) {
        if (r.handle == handle) return index;
        ++index;
    }
    return std::nullopt;
}

const AabbBvh& SceneSnapshot::bvh() const {
    std::call_once(bvh_once_, [this] {
        std::vector<Aabb> boxes;
        boxes.reserve(count_);
        for (const ActorRow& r : rows()) boxes.push_back(r.bounds);
        bvh_ = std::make_unique<AabbBvh>(boxes);
    });
    return *bvh_;
}

u32 SceneSnapshot::chunks_shared_with(const SceneSnapshot& other) const noexcept {
    std::unordered_set<const Chunk*> theirs;
    for (const auto& c : other.chunks_) theirs.insert(c.get());
    u32 shared = 0;
    for (const auto& c : chunks_) shared += theirs.count(c.get()) ? 1u : 0u;
    return shared;
}

void SceneSnapshot::index_chunks() {
    chunk_start_.clear();
    chunk_first_key_.clear();
    count_ = 0;
    for (const auto& c : chunks_) {
        chunk_start_.push_back(count_);
        chunk_first_key_.push_back(row_key(c->rows.front().nodeid, c->rows.front().id, mutant_nodeid_only_key()));
        count_ += static_cast<u32>(c->rows.size());
    }
}

const MaterialNote* SceneSnapshot::material(u64 key) const noexcept {
    if (!materials_) return nullptr;
    const auto it = std::lower_bound(materials_->begin(), materials_->end(), key, [](const MaterialNote& m, u64 k) { return m.key < k; });
    return it != materials_->end() && it->key == key ? &*it : nullptr;
}

std::shared_ptr<const SceneSnapshot> SceneSnapshot::from_rows(DocVer ver, std::vector<ActorRow> rows, std::vector<MaterialNote> materials) {
    const bool nodeid_only = mutant_nodeid_only_key();
    std::sort(rows.begin(), rows.end(), [&](const ActorRow& a, const ActorRow& b) {
        return row_key(a.nodeid, a.id, nodeid_only) < row_key(b.nodeid, b.id, nodeid_only);
    });
    std::vector<const ActorRow*> view;
    view.reserve(rows.size());
    for (const ActorRow& r : rows) view.push_back(&r);
    auto regions = std::make_shared<const Regions>(derive_regions(view));
    for (ActorRow& r : rows) r.region = regions->primary(center_of(r.bounds));

    auto snap = std::make_shared<SceneSnapshot>();
    snap->ver = ver;
    snap->regions_ = std::move(regions);
    snap->materials_ = std::make_shared<const std::vector<MaterialNote>>(std::move(materials));
    // A rebuild (first publish, reopen, level switch) has no history: any earlier version needs a full resync.
    auto resync = std::make_shared<ChangeEntry>();
    resync->ver = ver;
    resync->changed.push_back("*");
    snap->changes_ = std::make_shared<const std::vector<std::shared_ptr<const ChangeEntry>>>(g_mutant_no_resync ? 0 : 1, std::move(resync));
    for (std::size_t i = 0; i < rows.size(); i += kChunkRows) {
        auto chunk = std::make_shared<Chunk>();
        const std::size_t end = std::min(rows.size(), i + kChunkRows);
        chunk->rows.assign(std::make_move_iterator(rows.begin() + i), std::make_move_iterator(rows.begin() + end));
        snap->chunks_.push_back(std::move(chunk));
    }
    snap->index_chunks();
    return snap;
}

std::shared_ptr<const SceneSnapshot> with_deltas_impl(const SceneSnapshot& before, std::span<const model::SceneDelta> deltas,
                                                      const RowSource& source, bool ignore_moves) {
    using model::DeltaKind;
    std::vector<ActorId>        touched;
    std::unordered_set<u32>     seen;
    std::unordered_set<u32>     slots_read;   // touched actors whose material slots may have changed
    bool                        materials_stale = false;
    bool                        reset = false;
    for (const model::SceneDelta& d : deltas) {
        if (d.kind == DeltaKind::ResourceChanged) {
            materials_stale |= source.names_material(d.resource);
            const std::optional<std::vector<ActorId>> drawing = source.actors_drawing(d.resource);
            if (!drawing) {
                reset = true;
                break;
            }
            for (const ActorId id : *drawing) {
                slots_read.insert(static_cast<u32>(id));
                if (seen.insert(static_cast<u32>(id)).second) touched.push_back(id);
            }
            continue;
        }
        if (d.kind == DeltaKind::Reset) {
            reset = true;
            break;
        }
        const bool row_delta = d.kind == DeltaKind::ActorAdded || d.kind == DeltaKind::ActorRemoved ||
                               d.kind == DeltaKind::ComponentChanged || (d.kind == DeltaKind::TransformChanged && !ignore_moves);
        if (!row_delta) continue;
        if (d.kind != DeltaKind::TransformChanged) slots_read.insert(static_cast<u32>(d.actor));
        if (seen.insert(static_cast<u32>(d.actor)).second) touched.push_back(d.actor);
    }
    if (reset) {
        {
            auto fresh = SceneSnapshot::from_rows(source.ver(), source.all_rows(), source.materials());
            auto log = std::make_shared<std::vector<std::shared_ptr<const ChangeEntry>>>(*before.changes_);
            auto entry = std::make_shared<ChangeEntry>();
            entry->ver = fresh->ver;
            entry->changed.push_back("*");
            log->push_back(std::move(entry));
            if (log->size() > kChangeLogDepth) log->erase(log->begin());
            const_cast<SceneSnapshot&>(*fresh).changes_ = std::move(log);
            return fresh;
        }
    }

    // Where each touched actor sits now (an O(n) read of ids; no row is copied by it).
    std::unordered_map<u32, u64> old_nodeid;
    std::unordered_map<u32, std::optional<u32>> old_parent;
    if (!touched.empty()) {
        for (const ActorRow& r : before.rows()) {
            if (!seen.count(static_cast<u32>(r.id))) continue;
            old_nodeid[static_cast<u32>(r.id)] = r.nodeid;
            old_parent[static_cast<u32>(r.id)] = r.parent;
        }
    }
    // A parent's kind (point or group) follows its children: when an actor gains, loses or changes its parent
    // (a reparent, an add, a removal), both parents are re-read.
    // Slots are read in one call for the actors that need them; a move keeps the slots the old row had.
    std::vector<ActorId> slot_ids;
    for (const ActorId id : touched)
        if (slots_read.count(static_cast<u32>(id))) slot_ids.push_back(id);
    const bool nodeid_only = mutant_nodeid_only_key();
    const auto key_less = [&](const ActorRow& r, const RowKey& k) { return row_key(r.nodeid, r.id, nodeid_only) < k; };
    // The chunk a key belongs to, by `before`'s chunk fronts: every edit below keeps each chunk inside its range.
    const auto chunk_for = [&](const RowKey& key) -> std::size_t {
        const auto& firsts = before.chunks_;
        const auto  it = std::upper_bound(firsts.begin(), firsts.end(), key, [&](const RowKey& k, const auto& c) {
            return k < row_key(c->rows.front().nodeid, c->rows.front().id, nodeid_only);
        });
        return it == firsts.begin() ? 0 : static_cast<std::size_t>(it - firsts.begin()) - 1;
    };
    const auto before_row = [&](const RowKey& key) -> const ActorRow* {
        if (before.chunks_.empty()) return nullptr;
        const auto& rows = before.chunks_[chunk_for(key)]->rows;
        const auto  at = std::lower_bound(rows.begin(), rows.end(), key, key_less);
        return at != rows.end() && row_key(at->nodeid, at->id, nodeid_only) == key ? &*at : nullptr;
    };

    std::vector<std::optional<ActorRow>> slot_rows = source.rows_of(slot_ids);
    std::size_t next_slot_row = 0;
    const auto read_row = [&](ActorId id) -> std::optional<ActorRow> {
        if (slots_read.count(static_cast<u32>(id))) return std::move(slot_rows[next_slot_row++]);
        std::optional<ActorRow> row = source.moved_row_of(id);
        if (row)
            if (const ActorRow* was = before_row(row_key(row->nodeid, row->id, nodeid_only))) {
                row->mats      = was->mats;
                row->mat_count = was->mat_count;
            }
        return row;
    };
    std::vector<u32>                     parents;
    std::vector<std::optional<ActorRow>> now_rows;
    now_rows.reserve(touched.size());
    perf::counters().bridge_actor_rereads += touched.size();
    for (const ActorId id : touched) {
        now_rows.push_back(read_row(id));
        const auto               was = old_parent.find(static_cast<u32>(id));
        const std::optional<u32> before_parent = was == old_parent.end() ? std::nullopt : was->second;
        const std::optional<u32> after_parent = now_rows.back() ? now_rows.back()->parent : std::nullopt;
        if (before_parent == after_parent) continue;
        if (before_parent) parents.push_back(*before_parent);
        if (after_parent) parents.push_back(*after_parent);
    }
    if (!g_mutant_stale_parent)
        for (const u32 p : parents)
            if (seen.insert(p).second) {
                ++perf::counters().bridge_actor_rereads;
                touched.push_back(static_cast<ActorId>(p));
                now_rows.push_back(read_row(static_cast<ActorId>(p)));
            }

    std::vector<std::shared_ptr<const SceneSnapshot::Chunk>> chunks = before.chunks_;
    std::unordered_map<std::size_t, std::shared_ptr<SceneSnapshot::Chunk>> copies;
    const auto writable = [&](std::size_t chunk) -> std::vector<ActorRow>& {
        auto& copy = copies[chunk];
        if (!copy) {
            copy = std::make_shared<SceneSnapshot::Chunk>(*chunks[chunk]);
            chunks[chunk] = copy;
        }
        return copy->rows;
    };
    if (chunks.empty()) chunks.push_back(std::make_shared<SceneSnapshot::Chunk>());

    auto entry = std::make_shared<ChangeEntry>();
    std::vector<std::string> changed_handles;
    for (std::size_t k = 0; k < touched.size(); ++k) {
        const ActorId           id = touched[k];
        const auto              old = old_nodeid.find(static_cast<u32>(id));
        std::optional<ActorRow> now = std::move(now_rows[k]);
        if (old != old_nodeid.end() && (!now || now->nodeid != old->second)) {
            const RowKey key = row_key(old->second, id, nodeid_only);
            auto& rows = writable(chunk_for(key));
            const auto at = std::lower_bound(rows.begin(), rows.end(), key, key_less);
            if (at != rows.end() && row_key(at->nodeid, at->id, nodeid_only) == key) {
                (now ? entry->changed : entry->removed).push_back(at->handle);
                rows.erase(at);
            }
        }
        if (!now) continue;
        const RowKey key = row_key(now->nodeid, now->id, nodeid_only);
        auto& rows = writable(chunk_for(key));
        const auto at = std::lower_bound(rows.begin(), rows.end(), key, key_less);
        if (at != rows.end() && row_key(at->nodeid, at->id, nodeid_only) == key) {
            entry->changed.push_back(now->handle);
            *at = std::move(*now);
        } else {
            if (old == old_nodeid.end()) entry->added.push_back(now->handle);
            rows.insert(at, std::move(*now));
        }
    }

    // Split oversized chunks, drop empty ones.
    std::vector<std::shared_ptr<const SceneSnapshot::Chunk>> tidy;
    tidy.reserve(chunks.size() + 2);
    for (auto& c : chunks) {
        if (c->rows.empty()) continue;
        if (c->rows.size() <= 2 * SceneSnapshot::kChunkRows) {
            tidy.push_back(std::move(c));
            continue;
        }
        auto lo = std::make_shared<SceneSnapshot::Chunk>(), hi = std::make_shared<SceneSnapshot::Chunk>();
        const std::size_t half = c->rows.size() / 2;
        lo->rows.assign(c->rows.begin(), c->rows.begin() + half);
        hi->rows.assign(c->rows.begin() + half, c->rows.end());
        tidy.push_back(std::move(lo));
        tidy.push_back(std::move(hi));
    }

    std::vector<const ActorRow*> view;
    view.reserve(before.count_ + touched.size());
    for (const auto& c : tidy)
        for (const ActorRow& r : c->rows) view.push_back(&r);
    Regions derived = derive_regions(view);
    std::shared_ptr<const Regions> regions =
        derived == *before.regions_ ? before.regions_ : std::make_shared<const Regions>(std::move(derived));
    // Re-tag: every row when the regions moved, else only rows in copied chunks (the ones that changed).
    for (auto& c : tidy) {
        const bool copied = std::any_of(copies.begin(), copies.end(), [&](const auto& kv) { return kv.second.get() == c.get(); }) ||
                            c.use_count() == 1;
        if (!copied && regions == before.regions_) continue;
        bool differs = false;
        for (const ActorRow& r : c->rows) differs |= r.region != regions->primary(center_of(r.bounds));
        if (!differs) continue;
        auto fresh = copied ? std::const_pointer_cast<SceneSnapshot::Chunk>(c) : std::make_shared<SceneSnapshot::Chunk>(*c);
        for (ActorRow& r : fresh->rows) r.region = regions->primary(center_of(r.bounds));
        c = std::move(fresh);
    }

    auto snap = std::make_shared<SceneSnapshot>();
    snap->ver = source.ver();
    snap->chunks_ = std::move(tidy);
    snap->regions_ = std::move(regions);
    snap->materials_ = materials_stale ? std::make_shared<const std::vector<MaterialNote>>(source.materials()) : before.materials_;
    auto log = std::make_shared<std::vector<std::shared_ptr<const ChangeEntry>>>(*before.changes_);
    entry->ver = snap->ver;
    if (!entry->added.empty() || !entry->removed.empty() || !entry->changed.empty()) {
        log->push_back(std::move(entry));
        if (log->size() > kChangeLogDepth) log->erase(log->begin());
    }
    snap->changes_ = std::move(log);
    snap->index_chunks();
    return snap;
}

void ChangeMerge::fold(const ChangeEntry& e) {
    const auto note = [this](const std::string& handle, Net now) {
        const auto [at, fresh] = net_.try_emplace(handle, now);
        if (fresh) {
            order_.push_back(handle);
            return;
        }
        Net& net = at->second;
        if (now == Net::Added) net = net == Net::Removed ? Net::Changed : Net::Added;
        else if (now == Net::Removed) net = net == Net::Added ? Net::Gone : Net::Removed;
        else if (net == Net::Gone || net == Net::Removed) net = Net::Changed;
    };
    for (const std::string& h : e.added) note(h, Net::Added);
    for (const std::string& h : e.changed) note(h, Net::Changed);
    for (const std::string& h : e.removed) note(h, Net::Removed);
}

ChangeEntry ChangeMerge::take(DocVer ver) {
    ChangeEntry out;
    out.ver = ver;
    for (std::string& h : order_) {
        switch (net_[h]) {
        case Net::Added: out.added.push_back(std::move(h)); break;
        case Net::Changed: out.changed.push_back(std::move(h)); break;
        case Net::Removed: out.removed.push_back(std::move(h)); break;
        case Net::Gone: break;
        }
    }
    order_.clear();
    net_.clear();
    return out;
}

std::shared_ptr<const SceneSnapshot> rebased(const SceneSnapshot& staged, const SceneSnapshot& log_from, DocVer ver, ChangeEntry merged) {
    auto snap                 = std::make_shared<SceneSnapshot>();
    snap->ver                 = ver;
    snap->chunks_             = staged.chunks_;
    snap->chunk_start_        = staged.chunk_start_;
    snap->chunk_first_key_    = staged.chunk_first_key_;
    snap->count_              = staged.count_;
    snap->regions_            = staged.regions_;
    snap->materials_          = staged.materials_;
    auto log = std::make_shared<std::vector<std::shared_ptr<const ChangeEntry>>>(*log_from.changes_);
    if (!merged.added.empty() || !merged.removed.empty() || !merged.changed.empty()) {
        merged.ver = ver;
        log->push_back(std::make_shared<const ChangeEntry>(std::move(merged)));
        if (log->size() > kChangeLogDepth) log->erase(log->begin());
    }
    snap->changes_ = std::move(log);
    return snap;
}

std::shared_ptr<const SceneSnapshot> with_deltas(const SceneSnapshot& before, std::span<const model::SceneDelta> deltas,
                                                 const RowSource& source) {
    return with_deltas_impl(before, deltas, source, false);
}

std::shared_ptr<const SceneSnapshot> with_deltas_ignoring_moves(const SceneSnapshot& before, std::span<const model::SceneDelta> deltas,
                                                                const RowSource& source) {
    return with_deltas_impl(before, deltas, source, true);
}

std::string first_row_difference(const SceneSnapshot& a, const SceneSnapshot& b) {
    if (a.size() != b.size()) return "row count " + std::to_string(a.size()) + " vs " + std::to_string(b.size());
    auto ia = a.rows().begin(), ib = b.rows().begin();
    for (u32 i = 0; i < a.size(); ++i, ++ia, ++ib) {
        const ActorRow &x = *ia, &y = *ib;
        const char* field = nullptr;
        if (x.nodeid != y.nodeid) field = "nodeid";
        else if (x.handle != y.handle) field = "handle";
        else if (x.id != y.id) field = "id";
        else if (x.name != y.name) field = "name";
        else if (x.kind != y.kind || x.f2_kind != y.f2_kind) field = "kind";
        else if (x.region != y.region) field = "region";
        else if (!same_box(x.bounds, y.bounds)) field = "bounds";
        else if (x.yaw != y.yaw || x.up_axis != y.up_axis || x.tilted != y.tilted) field = "orientation";
        else if (x.parent != y.parent) field = "parent";
        else if (x.team != y.team || x.scripts != y.scripts || x.tags != y.tags) field = "team/scripts/tags";
        else if (x.mats != y.mats || x.mat_count != y.mat_count) field = "mats";
        else if (x.facing != y.facing || x.facing_estimated != y.facing_estimated || x.created_by != y.created_by) field = "facing/created_by";
        if (field) return std::string(field) + " differs at row " + std::to_string(i) + " (" + describe(x) + ")";
    }
    return {};
}

}  // namespace echo::agent
