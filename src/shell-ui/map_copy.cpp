#include <ui/map_copy.hpp>

#include <algorithm>
#include <cstring>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

#include <ui/collision_overlay.hpp>

namespace echo::ui {
namespace {

using Clock = std::chrono::steady_clock;

// Everything but the objects and resources. The binding stops compiling when the Document gains a member.
model::Document without_lists(const model::Document& doc) {
    const auto& [identity, actors, resources, gamemode, schema_version, level, export_name, lights, script_const_edits, canvas_edits,
                 stock_graph_edits, hidden_backdrop, deleted_backdrop, backdrop_materials, backdrop_source, kept_bakes, vis_zones, vis_rules,
                 quest_overrides, derived_marks, feature_origins, damaged_feature_origins] = doc;
    return {identity, {}, {}, gamemode, schema_version, level, export_name, lights, script_const_edits, canvas_edits,
            stock_graph_edits, hidden_backdrop, deleted_backdrop, backdrop_materials, backdrop_source, kept_bakes, vis_zones, vis_rules,
            quest_overrides, derived_marks, feature_origins, damaged_feature_origins};
}

// Equal to the bit, so 0 and -0 differ. Padding can only make equal values look different, which costs one copy.
template <class T>
    requires std::is_trivially_copyable_v<T>
bool same(const T& a, const T& b) noexcept {
    return std::memcmp(&a, &b, sizeof(T)) == 0;
}

bool same(const std::pair<FieldId, model::FieldValue>&, const std::pair<FieldId, model::FieldValue>&);
bool same(const model::ComponentInstance&, const model::ComponentInstance&);
bool same(const model::ScenePropRow&, const model::ScenePropRow&);
bool same(const model::SceneShape&, const model::SceneShape&);

template <class T>
bool same_lists(const std::vector<T>& a, const std::vector<T>& b) {
    return std::ranges::equal(a, b, [](const T& x, const T& y) { return same(x, y); });
}

bool same(const model::FieldValue& a, const model::FieldValue& b) {
    if (a.kind != b.kind || a.v.index() != b.v.index()) return false;
    return std::visit(
        [&](const auto& value) {
            using Value = std::remove_cvref_t<decltype(value)>;
            if constexpr (std::is_same_v<Value, std::vector<u8>>) return value == std::get<Value>(b.v);
            else return same(value, std::get<Value>(b.v));
        },
        a.v);
}

bool same(const std::pair<FieldId, model::FieldValue>& a, const std::pair<FieldId, model::FieldValue>& b) {
    return a.first == b.first && same(a.second, b.second);
}

bool same(const model::ComponentInstance& a, const model::ComponentInstance& b) {
    const auto& [system, instance_name, fields] = a;
    return system == b.system && instance_name == b.instance_name && same_lists(fields, b.fields);
}

bool same(const model::ScenePropRow& a, const model::ScenePropRow& b) {
    const auto& [table, bytes, owner_offset, pose_offset] = a;
    return table == b.table && bytes == b.bytes && owner_offset == b.owner_offset && pose_offset == b.pose_offset;
}

bool same(const model::SceneShape& a, const model::SceneShape& b) {
    const auto& [key, map1_key, node_type, names, geometry, shape_list_entry, map1_position] = a;
    return key == b.key && map1_key == b.map1_key && node_type == b.node_type && names == b.names && geometry == b.geometry
           && shape_list_entry == b.shape_list_entry && map1_position == b.map1_position;
}

bool same(const model::SceneNode& a, const model::SceneNode& b) {
    const auto& [names, w0, w8, w52, has_w48, w48_stock, ref_pose, shapes, owned_shapes] = a;
    return names == b.names && w0 == b.w0 && w8 == b.w8 && w52 == b.w52 && has_w48 == b.has_w48 && w48_stock == b.w48_stock
           && same(ref_pose, b.ref_pose) && same_lists(shapes, b.shapes) && owned_shapes == b.owned_shapes;
}

bool same(const model::Actor& a, const model::Actor& b) {
    const auto& [id, name, nodeid, parent, transform, visible, components, scene_rows, scene_node] = a;
    return id == b.id && nodeid == b.nodeid && parent == b.parent && visible == b.visible && same(transform, b.transform) && name == b.name
           && scene_node.has_value() == b.scene_node.has_value() && (!scene_node || same(*scene_node, *b.scene_node))
           && same_lists(scene_rows, b.scene_rows) && same_lists(components, b.components);
}

using ResourceKey = model::CommandStack::ResourceKey;

struct ResourceKeyHash {
    std::size_t operator()(const ResourceKey& k) const noexcept {
        return std::hash<u64>{}(static_cast<u64>(k.name) * 0x9E3779B97F4A7C15ull + static_cast<u64>(k.kind));
    }
};

ResourceKey key_of(const model::Resource& r) { return {r.kind, r.name}; }

constexpr u64 kTakenOver = ~0ull;   // no resource has this generation

std::vector<MapCopy*>& living() {
    static std::vector<MapCopy*> copies;
    return copies;
}

}  // namespace

// Makes a snapshot of the map as it is now out of an older one, moving over what is the same. Between two steps the map
// may change only in ways the reader does not look at; objects and resources stay where they are in their lists.
struct MapCopy::Refresh {
    Refresh(const EditorController& c, EditorController::DocumentSnapshot older) {
        const model::Document& live = c.document();
        next.document = std::make_shared<model::Document>(without_lists(live));
        next.document->actors.reserve(live.actors.size());
        next.document->resources.reserve(live.resources.size());
        next.generations.reserve(live.resources.size());
        next.stack = c.session().commands().serial();
        next.content = c.content_stamp();
        if (older.document == nullptr || older.document.use_count() != 1 || older.stack != next.stack) return;
        actors = std::move(older.document->actors);
        resources = std::move(older.document->resources);
        generations = std::move(older.generations);
        actor_at.reserve(actors.size());
        for (std::size_t i = 0; i < actors.size(); ++i) actor_at.emplace(static_cast<u64>(actors[i].id), i);
        resource_at.reserve(resources.size());
        for (std::size_t i = 0; i < resources.size(); ++i) resource_at.emplace(key_of(resources[i]), i);
    }

    // True once the snapshot is whole. Each call gets at least one item further.
    bool step(const EditorController& c, Clock::time_point until) {
        const model::Document& live = c.document();
        model::Document&       copy = *next.document;
        while (copy.actors.size() < live.actors.size()) {
            add(live.actors[copy.actors.size()]);
            if (Clock::now() >= until) return false;
        }
        const model::CommandStack& stack = c.session().commands();
        while (copy.resources.size() < live.resources.size()) {
            const model::Resource& r = live.resources[copy.resources.size()];
            add(r, stack.resource_generation(key_of(r)));
            if (Clock::now() >= until) return false;
        }
        return true;
    }

    // Stops halfway: the parts of both copies, for the next Refresh to take over.
    EditorController::DocumentSnapshot parts() && {
        for (model::Actor& a : actors)
            if (a.id != ActorId{}) next.document->actors.push_back(std::move(a));
        for (std::size_t i = 0; i < resources.size(); ++i) {
            if (generations[i] == kTakenOver) continue;
            next.document->resources.push_back(std::move(resources[i]));
            next.generations.push_back(generations[i]);
        }
        return std::move(next);
    }

    EditorController::DocumentSnapshot next;

private:
    void add(const model::Actor& live) {
        std::vector<model::Actor>& out = next.document->actors;
        const auto                 at = actor_at.find(static_cast<u64>(live.id));
        if (at == actor_at.end()) {
            out.push_back(live);
            return;
        }
        model::Actor& old = actors[at->second];
        if (!same(old, live)) old = live;
        out.push_back(std::move(old));
        old.id = {};
        actor_at.erase(at);
    }

    void add(const model::Resource& live, u64 generation) {
        std::vector<model::Resource>& out = next.document->resources;
        next.generations.push_back(generation);
        const auto at = resource_at.find(key_of(live));
        if (at == resource_at.end()) {
            out.push_back(live);
            return;
        }
        model::Resource& old = resources[at->second];
        if (generations[at->second] != generation && overlay_fault() != OverlayFault::StaleSnapshot) old = live;
        else old.id = live.id;
        out.push_back(std::move(old));
        generations[at->second] = kTakenOver;
        resource_at.erase(at);
    }

    std::vector<model::Actor>                                     actors;   // of the older copy; a moved one has no id
    std::vector<model::Resource>                                  resources;
    std::vector<u64>                                              generations;
    std::unordered_map<u64, std::size_t>                          actor_at;
    std::unordered_map<ResourceKey, std::size_t, ResourceKeyHash> resource_at;
};

MapCopy::MapCopy(After after) : after_(after) { living().push_back(this); }
MapCopy::~MapCopy() { std::erase(living(), this); }

void MapCopy::forget_all() {
    for (MapCopy* copy : living()) {
        copy->running_.reset();
        copy->last_ = {};
    }
}

std::shared_ptr<const model::Document> MapCopy::next(const EditorController& c, u64 change) {
    const std::optional<EditorController::ShippedCollisionInput> input = next_input(c, change);
    return input ? input->document : nullptr;
}

std::optional<EditorController::ShippedCollisionInput> MapCopy::next_input(const EditorController& c, u64 change) {
    const auto until = Clock::now() + kStep;
    if (running_ == nullptr || document_ != c.document_generation() || change_ != change) {
        if (running_ != nullptr) last_ = std::move(*running_).parts();
        running_ = std::make_unique<Refresh>(c, std::exchange(last_, {}));
        document_ = c.document_generation();
        change_ = change;
    }
    if (!running_->step(c, until)) return std::nullopt;
    EditorController::DocumentSnapshot whole = std::move(running_->next);
    running_.reset();
    EditorController::ShippedCollisionInput input{whole.document, c.session().corpus(), c.session().settings().level_name, whole.stack, whole.generations};
    if (after_ == After::Kept) last_ = std::move(whole);
    return input;
}

std::optional<EditorController::ShippedCollisionInput> EditorController::shipped_collision_input() const {
    DocumentSnapshot fresh;
    return shipped_collision_input(fresh);
}

std::optional<EditorController::ShippedCollisionInput> EditorController::shipped_collision_input(DocumentSnapshot& reuse) const {
    if (!session_.is_open()) return std::nullopt;
    const model::Document&     live = document();
    const model::CommandStack& stack = session_.commands();
    const auto                 same_resources = [&] {
        return std::ranges::equal(live.resources, reuse.generations, {}, [&](const model::Resource& r) { return stack.resource_generation(key_of(r)); });
    };
    const bool only_moved = reuse.document != nullptr && reuse.document.use_count() == 1 && reuse.stack == stack.serial()
                            && reuse.content == content_stamp() && reuse.document->actors.size() == live.actors.size() && same_resources();
    if (only_moved) {
        std::vector<model::Actor>    actors = std::move(reuse.document->actors);
        std::vector<model::Resource> resources = std::move(reuse.document->resources);
        for (std::size_t i = 0; i < actors.size(); ++i) actors[i].transform = live.actors[i].transform;
        *reuse.document = without_lists(live);
        reuse.document->actors = std::move(actors);
        reuse.document->resources = std::move(resources);
    } else {
        MapCopy::Refresh refresh(*this, std::move(reuse));
        refresh.step(*this, Clock::time_point::max());
        reuse = std::move(refresh.next);
    }
    return ShippedCollisionInput{reuse.document, session_.corpus(), session_.settings().level_name, reuse.stack, reuse.generations};
}

}  // namespace echo::ui
