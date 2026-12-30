// The node-graph rebuild, +816 by index, word48, the shape set and
// scene_graph_check (FROMSCRATCH_PLAN §4.2a).
#include <echo/codecs/scene_graph.hpp>

#include <echo/codecs/collision_model.hpp>
#include <echo/codecs/emitters.hpp>
#include <echo/codecs/game_level_shapes.hpp>
#include <echo/codecs/placement_model.hpp>
#include <echo/codecs/shape_list.hpp>
#include <echo/codecs/tables.hpp>
#include <echo/codecs/visibility_resource.hpp>
#include <echo/document-model/document.hpp>
#include <echo/document-model/kit_place.hpp>
#include <echo/document-model/minted_name.hpp>
#include <echo/foundation/id_name.hpp>

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace echo::codecs {
namespace {

constexpr u32 kNone = 0xFFFFFFFFu;
constexpr u64 kIndexHigh = 0xFFFFFFFF00000000ull;
constexpr u32 kActorNodeType = 0;

bool signed_less(u64 a, u64 b) { return static_cast<i64>(a) < static_cast<i64>(b); }

std::string actor_text(u64 nodeid) { return foundation::id_name(nodeid, foundation::IdKind::Actor); }
std::string node_text(u64 key) { return foundation::id_name(key, foundation::IdKind::Object); }

struct IdSubject {   // 2.2: a refusal about one object keeps it as an id beside its name
    u64 id = 0;
    foundation::IdKind kind = foundation::IdKind::Object;
    std::string text;
};

IdSubject actor_subject(u64 nodeid) { return {nodeid, foundation::IdKind::Actor, actor_text(nodeid)}; }
IdSubject node_subject(u64 key) { return {key, foundation::IdKind::Object, node_text(key)}; }

Diagnostic blocking(std::string code, std::string message, std::string subject = {}) {
    return Diagnostic{Severity::Blocking, std::move(code), std::move(message), std::move(subject), {}};
}

Diagnostic blocking(std::string code, std::string message, IdSubject subject) {
    Diagnostic d = blocking(std::move(code), std::move(message), std::move(subject.text));
    d.subject_id = subject.id;
    d.subject_kind = subject.kind;
    return d;
}

template <class T, class Subject = std::string>
Result<T> refuse(std::string code, std::string message, Subject subject = {}) {
    return Result<T>(std::vector<Diagnostic>{blocking(std::move(code), std::move(message), std::move(subject))});
}

template <class T, class U>
Result<T> carry(const Result<U>& from) {
    return Result<T>(std::vector<Diagnostic>(from.diagnostics().begin(), from.diagnostics().end()));
}

const model::OpaqueBody* stored_scene(const model::Document& doc) {
    static const auto name = static_cast<ResourceNameHash>(static_cast<u64>(rad_hash("CGSceneResourceWin10")));
    for (const model::Resource& res : doc.resources) {
        if (res.kind == model::ResourceKind::Opaque && res.name == name) return std::get_if<model::OpaqueBody>(&res.body);
    }
    return nullptr;
}

struct StoredScene {
    ScenePlacementModel model;
    SceneResource       scene;
};

Result<StoredScene> read_stored_scene(const model::Document& doc) {
    const model::OpaqueBody* body = stored_scene(doc);
    if (body == nullptr) {
        return refuse<StoredScene>("SCN.EMIT.NO_SCENE", "the level holds no CGSceneResourceWin10; re-import the level");
    }
    Result<ScenePlacementModel> model = scene_model_from_body(*body);
    if (!model.has_value()) return carry<StoredScene>(model);
    Result<SceneResource> scene = decode_scene_resource(model.value().remainder);
    if (!scene.has_value()) return carry<StoredScene>(scene);
    return Result<StoredScene>(StoredScene{std::move(model.value()), std::move(scene.value())});
}

// Binary search the way SNodeGraph::Parent(CSymbol64) does: signed compare, the row position is the node id.
std::optional<u32> node_of_key(const std::vector<SceneKeyValue>& rows, u64 key) {
    const auto at = std::lower_bound(rows.begin(), rows.end(), key,
                                     [](const SceneKeyValue& kv, u64 k) { return signed_less(kv.key, k); });
    if (at == rows.end() || at->key != key) return std::nullopt;
    return static_cast<u32>(at - rows.begin());
}

bool same_bits(const void* a, const void* b, std::size_t n) { return std::memcmp(a, b, n) == 0; }

// SShapeLists (+904): six arrays, each {map0 tailed, map1 tailed, rows}; arrays 0-3 have fixed strides and
// 4 (spline) and 5 carry nested tables (walk = our notes skip_shapes, which consumes every
// stock file exactly).
struct ShapeArray {
    std::vector<SceneKeyValue>      map0, map1;
    std::vector<std::span<const u8>> rows;
};
struct ShapeLists {
    std::array<ShapeArray, 6> arrays;
};

class Reader {
public:
    explicit Reader(std::span<const u8> b) : b_(b) {}
    bool u32v(u32& v) {
        if (p_ + 4 > b_.size()) return fail();
        std::memcpy(&v, b_.data() + p_, 4);
        p_ += 4;
        return true;
    }
    bool skip(std::size_t n) {
        if (n > b_.size() - p_) return fail();
        p_ += n;
        return true;
    }
    bool skip_table(std::size_t stride) {
        u32 n = 0;
        return u32v(n) && skip(std::size_t{n} * stride);
    }
    bool kv_table(std::vector<SceneKeyValue>& out) {
        u32 n = 0;
        if (!u32v(n) || std::size_t{n} * 16 > b_.size() - p_) return fail();
        out.resize(n);
        if (n != 0) std::memcpy(out.data(), b_.data() + p_, std::size_t{n} * 16);
        p_ += std::size_t{n} * 16;
        return skip(4);
    }
    std::size_t pos() const { return p_; }
    std::span<const u8> span(std::size_t from) const { return b_.subspan(from, p_ - from); }
    bool ok() const { return ok_; }
    bool at_end() const { return p_ == b_.size(); }

private:
    bool fail() { ok_ = false; return false; }
    std::span<const u8> b_;
    std::size_t         p_{0};
    bool                ok_{true};
};

Result<ShapeLists> decode_shape_lists(std::span<const u8> bytes) {
    static constexpr std::size_t kFixed[4] = {12, 32, 16, 40};
    ShapeLists out;
    Reader r(bytes);
    for (std::size_t a = 0; a < 6 && r.ok(); ++a) {
        ShapeArray& arr = out.arrays[a];
        u32 n = 0;
        if (!r.kv_table(arr.map0) || !r.kv_table(arr.map1) || !r.u32v(n)) break;
        arr.rows.reserve(n);
        for (u32 i = 0; i < n && r.ok(); ++i) {
            const std::size_t from = r.pos();
            if (a < 4) {
                r.skip(kFixed[a]);
            } else if (a == 4) {
                r.skip(4) && r.skip_table(4) && r.skip_table(12) && r.skip(4) && r.skip_table(12) && r.skip_table(12);
            } else {
                r.skip_table(16) && r.skip(24) && r.skip_table(12);
            }
            arr.rows.push_back(r.span(from));
        }
    }
    if (!r.ok() || !r.at_end()) {
        return refuse<ShapeLists>("SCN.SHAPES.DECODE", "the scene's shape lists (+904) do not parse as six shape arrays");
    }
    return Result<ShapeLists>(std::move(out));
}

// table_u32_b node type -> SShapeLists array (R-K3B §1, [V] by count match).
std::optional<u8> shape_array_of_type(u32 type) {
    switch (type) {
        case 6: return 4;
        case 7: return 0;
        case 8: return 1;
        case 9: return 2;
        case 10: return 3;
        default: return std::nullopt;
    }
}

}  // namespace

Result<LogicalGraph> decode_logical_graph(const SceneNodeGraph& g) {
    const std::size_t n = g.slot_by_name.rows.size();
    if (g.vertices.size() != n || g.vertex_of_node.size() != n || g.table_u32_b.size() != n || g.names.size() != n
        || g.edges.size() != g.edges_by_target.size()) {
        return refuse<LogicalGraph>("SCN.GRAPH.DECODE",
            "the scene node graph's tables disagree in size (" + std::to_string(n) + " keys, "
                + std::to_string(g.vertices.size()) + " vertices)");
    }
    LogicalGraph out;
    out.nodes.resize(n);
    for (std::size_t node = 0; node < n; ++node) {
        LogicalNode& ln = out.nodes[node];
        ln.key = g.slot_by_name.rows[node].key;
        ln.type = g.table_u32_b[node];
        ln.names = g.names[node];
        const u32 vertex = g.vertex_of_node[node];
        if (vertex >= n) return refuse<LogicalGraph>("SCN.GRAPH.DECODE", "node " + std::to_string(node) + " maps to no vertex");
        const u32 edge = g.vertices[vertex].parent_edge;
        if (edge == kNone) continue;
        if (edge >= g.edges.size() || g.edges[edge].from_node >= n) {
            return refuse<LogicalGraph>("SCN.GRAPH.DECODE", "node " + std::to_string(node) + " has a parent edge outside the graph");
        }
        ln.parent = g.slot_by_name.rows[g.edges[edge].from_node].key;
    }
    return Result<LogicalGraph>(std::move(out));
}

Result<SceneNodeGraph> rebuild_scene_graph(const LogicalGraph& lg) {
    const std::size_t n = lg.nodes.size();
    std::vector<u32> order(n);
    for (u32 i = 0; i < n; ++i) order[i] = i;
    std::sort(order.begin(), order.end(), [&](u32 a, u32 b) { return signed_less(lg.nodes[a].key, lg.nodes[b].key); });

    SceneNodeGraph g;
    g.slot_by_name.rows.resize(n);
    g.table_u32_b.resize(n);
    g.names.resize(n);
    for (u32 id = 0; id < n; ++id) {
        const LogicalNode& ln = lg.nodes[order[id]];
        if (id != 0 && g.slot_by_name.rows[id - 1].key == ln.key) {
            return refuse<SceneNodeGraph>("SCN.GRAPH.DUPLICATE_KEY",
                "two scene nodes share the key " + node_text(ln.key) + "; every node needs its own name", node_subject(ln.key));
        }
        g.slot_by_name.rows[id] = SceneKeyValue{ln.key, id};
        g.table_u32_b[id] = ln.type;
        g.names[id] = ln.names;
    }

    std::vector<u32> parent(n, kNone);
    for (u32 id = 0; id < n; ++id) {
        const LogicalNode& ln = lg.nodes[order[id]];
        if (!ln.parent) continue;
        const std::optional<u32> p = node_of_key(g.slot_by_name.rows, *ln.parent);
        if (!p) {
            return refuse<SceneNodeGraph>("SCN.GRAPH.DANGLING_PARENT",
                "scene node " + node_text(ln.key) + " names a parent " + node_text(*ln.parent) + " that is not in the graph", node_subject(ln.key));
        }
        parent[id] = *p;
    }
    // A cycle would send the engine's parent walk round forever.
    std::vector<u8> state(n, 0);
    for (u32 start = 0; start < n; ++start) {
        std::vector<u32> path;
        u32 v = start;
        while (v != kNone && state[v] == 0) {
            state[v] = 1;
            path.push_back(v);
            v = parent[v];
        }
        if (v != kNone && state[v] == 1) {
            return refuse<SceneNodeGraph>("SCN.GRAPH.CYCLE",
                "scene node " + node_text(g.slot_by_name.rows[v].key) + " is its own ancestor", node_subject(g.slot_by_name.rows[v].key));
        }
        for (u32 p : path) state[p] = 2;
    }

    // Stock numbering (gate (a), 30/30 non-empty graphs): one edge per non-root node, numbered by child id
    // ascending; each child list runs in ascending child id from the parent's word0.
    g.vertices.resize(n);
    g.vertex_of_node.resize(n);
    std::vector<u32> first_child(n, kNone);
    std::vector<u32> child_of_edge;
    for (u32 id = 0; id < n; ++id) {
        if (parent[id] != kNone) child_of_edge.push_back(id);
    }
    const u32 edge_count = static_cast<u32>(child_of_edge.size());
    g.edges.resize(edge_count);
    g.edges_by_target.resize(edge_count);
    for (u32 e = edge_count; e-- > 0;) {
        const u32 child = child_of_edge[e];
        const u32 p = parent[child];
        g.edges[e] = SceneNodeEdge{p, kNone};
        g.edges_by_target[e] = SceneNodeEdge{child, first_child[p]};
        first_child[p] = e;
        g.vertices[child].parent_edge = e;
    }
    for (u32 id = 0; id < n; ++id) {
        if (parent[id] == kNone) {
            g.vertices[id].parent_edge = kNone;
            g.table_u32_a.push_back(id);
            g.edge_index_a.rows.push_back(kIndexHigh | id);
        }
        if (first_child[id] == kNone) g.edge_index_b.rows.push_back(kIndexHigh | id);
        g.vertices[id].word0 = first_child[id];
        g.vertices[id].node = id;
        g.vertex_of_node[id] = id;
    }
    // Stock: both index tails are 1 on a non-empty graph without edges and 0 otherwise (30/30; 596 empty
    // graphs have 0).
    const u32 tail = (n != 0 && edge_count == 0) ? 1u : 0u;
    g.edge_index_a.tail = tail;
    g.edge_index_b.tail = tail;
    g.graph_words[0] = kNone;
    g.graph_words[1] = kNone;
    g.graph_words[2] = edge_count;
    g.graph_words[3] = edge_count;
    return Result<SceneNodeGraph>(std::move(g));
}

std::optional<u32> declared_actor_slot(const model::Actor& actor) {
    const model::ComponentInstance* extras =
        model::find_component(actor, actor_extras_system(), actor_extras_instance_name());
    if (extras == nullptr) return std::nullopt;
    const FieldId slot = slot_field();
    for (const auto& [id, value] : extras->fields) {
        if (id != slot) continue;
        if (const u32* raw = std::get_if<u32>(&value.v)) return *raw;
        return std::nullopt;
    }
    return std::nullopt;
}

Result<std::vector<const model::Actor*>> actor_table_order(const model::Document& doc) {
    std::vector<std::pair<u32, const model::Actor*>> declared;
    std::vector<const model::Actor*> created;
    for (const model::Actor* actor : model::actors_in_canonical_order(doc)) {
        if (const std::optional<u32> slot = declared_actor_slot(*actor)) declared.emplace_back(*slot, actor);
        else created.push_back(actor);
    }
    std::stable_sort(declared.begin(), declared.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    for (std::size_t i = 1; i < declared.size(); ++i) {
        if (declared[i].first != declared[i - 1].first) continue;
        const model::Actor& a = *declared[i].second;
        const std::string id = actor_text(static_cast<u64>(a.nodeid));
        return refuse<std::vector<const model::Actor*>>(
            "ASM.ACTOR.SLOT",
            "two actors claim the same actor-table slot; every u16 reference in the file addresses actors by that index",
            IdSubject{static_cast<u64>(a.nodeid), foundation::IdKind::Actor, a.name.empty() ? id : persistence::shown_actor_name(a.name) + " (" + id + ")"});
    }
    std::vector<const model::Actor*> order;
    order.reserve(declared.size() + created.size());
    std::size_t next = 0;
    u32 free_slot = 0;
    for (const model::Actor* actor : created) {
        while (next < declared.size() && declared[next].first <= free_slot) {
            order.push_back(declared[next].second);
            free_slot = declared[next].first + 1;
            ++next;
        }
        order.push_back(actor);
        ++free_slot;
    }
    for (; next < declared.size(); ++next) order.push_back(declared[next].second);
    std::stable_partition(order.begin(), order.end(), [](const model::Actor* a) { return a->scene_node.has_value(); });
    return Result<std::vector<const model::Actor*>>(std::move(order));
}

Result<std::vector<ActorId>> scene_block_order(const model::Document& doc) {
    Result<std::vector<const model::Actor*>> actors = actor_table_order(doc);
    if (!actors.has_value()) return carry<std::vector<ActorId>>(actors);
    std::vector<ActorId> order;
    order.reserve(actors.value().size());
    for (const model::Actor* a : actors.value()) order.push_back(a->id);
    return Result<std::vector<ActorId>>(std::move(order));
}

std::optional<u32> stock_category4_count(const model::Document& doc) {
    static const auto name = static_cast<ResourceNameHash>(static_cast<u64>(rad_hash("CGVisibilityResourceWin10")));
    if (stock_world_removed(doc)) return std::nullopt;
    for (const model::Resource& res : doc.resources) {
        if (res.kind != model::ResourceKind::Opaque || res.name != name) continue;
        const model::OpaqueBody* body = std::get_if<model::OpaqueBody>(&res.body);
        if (body == nullptr) return std::nullopt;
        Result<std::vector<u8>> bytes = visibility_model_from_body(*body);
        if (!bytes.has_value()) return std::nullopt;
        Result<VisibilityResource> pvs = decode_visibility_resource(bytes.value());
        if (!pvs.has_value()) return std::nullopt;
        return static_cast<u32>(pvs.value().categories[kActorCategory].count);
    }
    return std::nullopt;
}

namespace {
std::unordered_map<u64, const model::Actor*> actors_by_id(const model::Document& doc) {
    std::unordered_map<u64, const model::Actor*> out;
    out.reserve(doc.actors.size());
    for (const model::Actor& a : doc.actors) out.emplace(static_cast<u64>(a.id), &a);
    return out;
}

// The scene-block prefix of `order`: actors holding a scene_node. Refuses an order that interleaves them.
Result<std::vector<const model::Actor*>> scene_block_actors(const model::Document& doc, std::span<const ActorId> order) {
    const auto by_id = actors_by_id(doc);
    std::vector<const model::Actor*> block;
    bool in_block = true;
    for (ActorId id : order) {
        const auto it = by_id.find(static_cast<u64>(id));
        if (it == by_id.end()) return refuse<std::vector<const model::Actor*>>("SCN.GRAPH.ORDER", "the scene-block order names an actor the level does not hold");
        const bool has = it->second->scene_node.has_value();
        if (has && !in_block) return refuse<std::vector<const model::Actor*>>("SCN.GRAPH.ORDER", "the scene-block order puts an actor without a scene node before one with a scene node");
        in_block = in_block && has;
        if (has) block.push_back(it->second);
    }
    return Result<std::vector<const model::Actor*>>(std::move(block));
}
}  // namespace

Result<Word48Plan> plan_word48(const model::Document& doc, std::span<const ActorId> scene_block,
                               std::optional<u32> stock_category4_count) {
    Result<std::vector<const model::Actor*>> block = scene_block_actors(doc, scene_block);
    if (!block.has_value()) return carry<Word48Plan>(block);
    Word48Plan plan;
    plan.value.assign(block.value().size(), kNoWord48);
    u32 next = stock_category4_count.value_or(0);
    for (std::size_t i = 0; i < block.value().size(); ++i) {
        const model::SceneNode& node = *block.value()[i]->scene_node;
        if (!node.has_w48) continue;
        if (stock_category4_count && node.w48_stock) {
            if (*node.w48_stock >= *stock_category4_count) {
                return refuse<Word48Plan>("SCN.GRAPH.W48_RANGE",
                    "actor " + actor_text(static_cast<u64>(block.value()[i]->nodeid)) + " carries PVS index " + std::to_string(*node.w48_stock)
                        + ", outside the level's " + std::to_string(*stock_category4_count) + " category-4 entries; re-import the level",
                    actor_subject(static_cast<u64>(block.value()[i]->nodeid)));
            }
            plan.value[i] = *node.w48_stock;
            continue;
        }
        plan.value[i] = next++;
        if (stock_category4_count) ++plan.appended;
    }
    plan.category4_count = next;
    return Result<Word48Plan>(std::move(plan));
}

Result<std::vector<SceneTransform>> scene_transforms(const model::Document& doc, std::span<const ActorId> scene_block,
                                                     const Word48Plan& plan) {
    Result<std::vector<const model::Actor*>> block = scene_block_actors(doc, scene_block);
    if (!block.has_value()) return carry<std::vector<SceneTransform>>(block);
    if (plan.value.size() != block.value().size()) {
        return refuse<std::vector<SceneTransform>>("SCN.GRAPH.W48_PLAN", "the word48 plan does not have one value per scene-block actor");
    }
    std::vector<SceneTransform> rows(block.value().size());
    for (std::size_t i = 0; i < rows.size(); ++i) {
        const model::Actor& a = *block.value()[i];
        const model::SceneNode& node = *a.scene_node;
        SceneTransform& row = rows[i];
        row.word0 = node.w0;
        row.word8 = node.w8;
        row.rotation = a.transform.rot;
        row.position = a.transform.pos;
        row.scale = a.transform.scale.x;
        row.word48 = plan.value[i];
        row.word52 = node.w52;
    }
    return Result<std::vector<SceneTransform>>(std::move(rows));
}

Status check_scene_sources(const model::Document& doc) {
    const model::OpaqueBody* body = stored_scene(doc);
    if (body == nullptr) return Status{};
    Result<StoredScene> stored = read_stored_scene(doc);
    if (!stored.has_value()) return Status(std::vector<Diagnostic>(stored.diagnostics().begin(), stored.diagnostics().end()));
    const SceneNodeGraph& g = stored.value().scene.node_graph;
    const std::string message =
        "this project's scene data predates the current format; reopen it so it is upgraded, or re-import the level";
    std::unordered_set<u64> stored_actor_keys;
    for (std::size_t i = 0; i < g.slot_by_name.rows.size() && i < g.table_u32_b.size(); ++i) {
        if (g.table_u32_b[i] == kActorNodeType) stored_actor_keys.insert(g.slot_by_name.rows[i].key);
    }
    std::size_t with_node = 0;
    std::size_t stored_live = 0;
    for (const model::Actor& a : doc.actors) {
        const u64 key = static_cast<u64>(a.nodeid);
        const bool in_stored = stored_actor_keys.contains(key);
        stored_live += in_stored;
        with_node += a.scene_node.has_value();
        if (in_stored && !a.scene_node) return Status({blocking("SCN.GRAPH.NO_SOURCE", message, node_subject(key))});
    }
    // Every stored type-0 node is a +816 row (R-K3B §2). With no recorded add or delete, the scene block
    // equals the stored rows; an add shows as a scene_node outside the stored set, a delete as a stored key
    // with no live actor.
    const std::size_t stored_rows = stored.value().scene.transforms_816.size();
    const bool added = with_node != stored_live;
    const bool deleted = stored_live != stored_actor_keys.size();
    if (!added && !deleted && with_node != stored_rows) return Status({blocking("SCN.GRAPH.NO_SOURCE", message)});
    return Status{};
}

Result<LogicalGraph> logical_scene_graph(const model::Document& doc) {
    Result<StoredScene> stored = read_stored_scene(doc);
    if (!stored.has_value()) return carry<LogicalGraph>(stored);
    Result<LogicalGraph> decoded = decode_logical_graph(stored.value().scene.node_graph);
    if (!decoded.has_value()) return decoded;

    std::unordered_map<u64, const model::Actor*> by_id = actors_by_id(doc);
    LogicalGraph out;
    out.nodes.reserve(decoded.value().nodes.size() + doc.actors.size());
    // Level-owned: every stored node that is not an actor transform node (a deleted actor's node leaves), and
    // not a stored shape an actor's shape has taken over (compose_shape_set_from's rule).
    std::unordered_set<u64> owned_shapes;
    for (const model::Actor& a : doc.actors) {
        if (!a.scene_node) continue;
        for (const model::SceneShape& s : a.scene_node->shapes) owned_shapes.insert(s.key);
    }
    for (const LogicalNode& n : decoded.value().nodes) {
        if (n.type != kActorNodeType && !owned_shapes.contains(n.key)) out.nodes.push_back(n);
    }
    const std::size_t level_owned = out.nodes.size();
    // Canonical order, as every export stage: a reopened project lists its actors in that order, not the session's.
    for (const model::Actor* actor : model::actors_in_canonical_order(doc)) {
        const model::Actor& a = *actor;
        if (!a.scene_node) continue;
        LogicalNode node{static_cast<u64>(a.nodeid), kActorNodeType, a.scene_node->names, std::nullopt};
        if (a.parent) {
            const auto p = by_id.find(static_cast<u64>(*a.parent));
            if (p != by_id.end() && p->second->scene_node) node.parent = static_cast<u64>(p->second->nodeid);
        }
        out.nodes.push_back(node);
        for (const model::SceneShape& s : a.scene_node->shapes) {
            out.nodes.push_back(LogicalNode{s.key, s.node_type, s.names, static_cast<u64>(a.nodeid)});
        }
    }
    std::unordered_set<u64> keys;
    keys.reserve(out.nodes.size());
    for (const LogicalNode& n : out.nodes) keys.insert(n.key);
    for (std::size_t i = 0; i < level_owned; ++i) {
        if (out.nodes[i].parent && !keys.contains(*out.nodes[i].parent)) out.nodes[i].parent.reset();
    }
    return Result<LogicalGraph>(std::move(out));
}

Status scene_graph_check(const SceneGraphCheckInput& in) {
    std::vector<Diagnostic> red;
    Result<SceneResource> decoded = decode_scene_resource(in.scene);
    if (!decoded.has_value()) return Status(std::vector<Diagnostic>(decoded.diagnostics().begin(), decoded.diagnostics().end()));
    const SceneResource& scene = decoded.value();
    const SceneNodeGraph& g = scene.node_graph;
    const auto& keys = g.slot_by_name.rows;
    const std::size_t n = keys.size();
    if (g.vertices.size() != n || g.vertex_of_node.size() != n || g.table_u32_b.size() != n || g.names.size() != n
        || g.edges.size() != g.edges_by_target.size()) {
        return Status({blocking("SCN.CHECK.NODE_ID", "the node graph's tables disagree in size")});
    }

    for (std::size_t i = 0; i < n; ++i) {
        const std::optional<u32> found = node_of_key(keys, keys[i].key);
        const u32 vertex = g.vertex_of_node[i];
        if (!found || *found != i || keys[i].value != i || vertex >= n || g.vertices[vertex].node != i) {
            red.push_back(blocking("SCN.CHECK.NODE_ID",
                "key " + node_text(keys[i].key) + " at row " + std::to_string(i) + " is not found at its own position by a signed binary search, or its slot/vertex disagree",
                node_subject(keys[i].key)));
            break;
        }
    }

    // Edges and the root/leaf lists against the vertices.
    {
        std::vector<u32> roots, leaves;
        bool linked = true;
        for (u32 v = 0; v < n; ++v) {
            const SceneNodeVertex& vx = g.vertices[v];
            if (vx.parent_edge == kNone) roots.push_back(v);
            else linked = linked && vx.parent_edge < g.edges.size() && g.edges_by_target[vx.parent_edge].from_node == v;
            if (vx.word0 == kNone) leaves.push_back(v);
            std::size_t steps = 0;
            for (u32 e = vx.word0; e != kNone && linked; e = g.edges_by_target[e].word4) {
                linked = e < g.edges.size() && g.edges[e].from_node == v && ++steps <= g.edges.size();
            }
        }
        std::vector<u64> packed_roots, packed_leaves;
        for (u32 r : roots) packed_roots.push_back(kIndexHigh | r);
        for (u32 l : leaves) packed_leaves.push_back(kIndexHigh | l);
        const u32 e = static_cast<u32>(g.edges.size());
        if (!linked || roots != g.table_u32_a || packed_roots != g.edge_index_a.rows || packed_leaves != g.edge_index_b.rows
            || g.graph_words[2] != e || g.graph_words[3] != e || roots.size() + e != n) {
            red.push_back(blocking("SCN.CHECK.ROOTS_LEAVES",
                "the node graph's edges, root list or leaf list disagree with its vertices"));
        }
    }

    auto parent_key = [&](u64 key) -> std::optional<std::optional<u64>> {
        const std::optional<u32> node = node_of_key(keys, key);
        if (!node || g.vertex_of_node[*node] >= n) return std::nullopt;
        const u32 edge = g.vertices[g.vertex_of_node[*node]].parent_edge;
        if (edge == kNone) return std::optional<u64>{};
        if (edge >= g.edges.size() || g.edges[edge].from_node >= n) return std::nullopt;
        return std::optional<u64>{keys[g.edges[edge].from_node].key};
    };
    auto is_actor_node = [&](u64 key) {
        const std::optional<u32> node = node_of_key(keys, key);
        return node && g.table_u32_b[*node] == kActorNodeType;
    };

    for (const ExportedActor& a : in.actors) {
        if (!is_actor_node(a.nodeid)) continue;
        const std::optional<u64> want = (a.parent_nodeid && is_actor_node(*a.parent_nodeid)) ? a.parent_nodeid : std::nullopt;
        const auto got = parent_key(a.nodeid);
        if (!got || *got != want) {
            red.push_back(blocking("SCN.CHECK.PARENT",
                "actor " + actor_text(a.nodeid) + ": the engine's Parent() gives "
                    + (got && *got ? actor_text(**got) : got ? std::string("no parent") : std::string("an unreadable edge"))
                    + ", the actor table says " + (want ? actor_text(*want) : std::string("no parent")),
                actor_subject(a.nodeid)));
            break;
        }
    }

    const auto& rows = scene.transforms_816;
    std::size_t actor_nodes = 0;
    for (u32 t : g.table_u32_b) actor_nodes += t == kActorNodeType;
    if (rows.size() != actor_nodes || rows.size() > in.actors.size()) {
        red.push_back(blocking("SCN.CHECK.ROW_816",
            std::to_string(rows.size()) + " +816 rows for " + std::to_string(actor_nodes) + " actor nodes and "
                + std::to_string(in.actors.size()) + " actors"));
    } else {
        for (std::size_t i = 0; i < in.actors.size(); ++i) {
            const ExportedActor& a = in.actors[i];
            const bool in_block = i < rows.size();
            bool ok = in_block == is_actor_node(a.nodeid);
            if (ok && in_block) {
                ok = same_bits(&rows[i].rotation, &a.world.rot, sizeof(Quat)) && same_bits(&rows[i].position, &a.world.pos, sizeof(Vec3))
                     && same_bits(&rows[i].scale, &a.world.scale.x, sizeof(f32));
            }
            if (!ok) {
                red.push_back(blocking("SCN.CHECK.ROW_816",
                    "+816 row " + std::to_string(i) + " is not actor " + std::to_string(i) + " (" + actor_text(a.nodeid) + ")", actor_subject(a.nodeid)));
                break;
            }
        }
    }

    if (in.all_visible) {
        u32 next = 0;
        for (std::size_t i = 0; i < rows.size(); ++i) {
            if (rows[i].word48 == kNoWord48) continue;
            if (rows[i].word48 != next++) {
                red.push_back(blocking("SCN.CHECK.W48_DENSE",
                    "+816 row " + std::to_string(i) + " carries word48 " + std::to_string(rows[i].word48) + " where the dense rank is "
                        + std::to_string(next - 1)));
                break;
            }
        }
    }

    // Shapes: every shape node is in map0 of its array, and +872 and the game level agree on its index.
    std::vector<std::pair<u64, u8>> shape_nodes;
    for (std::size_t i = 0; i < n; ++i) {
        if (const std::optional<u8> arr = shape_array_of_type(g.table_u32_b[i])) shape_nodes.emplace_back(keys[i].key, *arr);
    }
    {
        std::unordered_map<u64, u32> shapes_under;   // node key -> shape nodes it parents
        for (const auto& shape : shape_nodes) {
            if (const auto parent = parent_key(shape.first); parent && *parent) ++shapes_under[**parent];
        }
        std::size_t short_owners = 0;
        std::string first;
        for (const ExportedActor& a : in.actors) {
            if (a.source_shapes == 0 && !a.shapes_not_copied) continue;
            const u32 want = a.shapes_not_copied ? 0 : a.source_shapes;
            const auto got = shapes_under.find(a.nodeid);
            const u32 have = got == shapes_under.end() ? 0 : got->second;
            if (have == want) continue;
            if (short_owners++ == 0) {
                first = "actor " + actor_text(a.nodeid) + " parents " + std::to_string(have) + " shape nodes where "
                      + (a.shapes_not_copied ? std::string("its recorded SCN.SHAPES.NOT_COPIED allows none")
                                             : "its source owns " + std::to_string(want));
            }
        }
        if (short_owners > 0) {
            red.push_back(blocking("SCN.CHECK.SHAPE_OWNER",
                first + (short_owners > 1 ? " (" + std::to_string(short_owners) + " actors in all)" : std::string()), first));
        }
    }
    if (in.game_level.empty()) {
        red.push_back(blocking("SCN.CHECK.NO_GAME_LEVEL", "no CGameLevelResource was given, so the shape clause cannot run"));
    } else {
        Result<ShapeLists> lists = decode_shape_lists(scene.shape_lists);
        Result<ShapeList> list872 = decode_shape_list(scene.block_872);
        Result<GameLevelResource> level = decode_game_level_resource(in.game_level);
        const auto keep_blocking = [&](const auto& result) {
            for (const Diagnostic& d : result.diagnostics()) {
                if (d.severity == Severity::Blocking) red.push_back(d);
            }
        };
        keep_blocking(lists);
        keep_blocking(list872);
        keep_blocking(level);
        if (lists.has_value() && list872.has_value() && level.has_value()) {
            std::unordered_map<u64, u64> level_index;   // key -> index, the game level's own map0 of each array
            for (const GameLevelShapeArray& array : level.value().shape_arrays) {
                for (const GameLevelShapeRow& row : array.map0) level_index.emplace(row.key, row.index);
            }
            // +872 orders shapes by CShapeRef kind (0 point, 1 line, 2 spline, 3, 4 box), which takes the arrays in
            // the order 0, 1, 4, 2, 3, 5; a shape's +872 index is its array's base there plus its map0 value
            // (200 of 200 stock lists).
            std::array<u64, 6> base872{};
            u64 next_base = 0;
            for (const std::size_t a : {0, 1, 4, 2, 3, 5}) {
                base872[a] = next_base;
                next_base += lists.value().arrays[a].map0.size();
            }
            for (const auto& [key, arr] : shape_nodes) {
                const auto& map0 = lists.value().arrays[arr].map0;
                const std::optional<u32> at = node_of_key(map0, key);
                const std::optional<std::size_t> in872 = shape_index_of_name(list872.value(), key);
                const auto in_level = level_index.find(key);
                if (!at || !in872 || in_level == level_index.end() || in_level->second != map0[*at].value
                    || *in872 != base872[arr] + map0[*at].value) {
                    const auto shown = [](bool found, u64 v) { return found ? std::to_string(v) : std::string("none"); };
                    red.push_back(blocking("SCN.CHECK.SHAPE_INDEX",
                        "shape " + node_text(key) + " (array " + std::to_string(arr) + ") is missing from, or indexed differently in, "
                            "map0 (" + shown(at.has_value(), at ? map0[*at].value : 0) + ") / +872 (" + shown(in872.has_value(), in872.value_or(0))
                            + ") / the game level (" + shown(in_level != level_index.end(), in_level != level_index.end() ? in_level->second : 0) + ")",
                        node_subject(key)));
                    break;
                }
            }
        }
    }
    return Status(std::move(red));
}

Result<std::vector<ExportedActor>> scene_check_actors(const model::Document& doc) {
    Result<std::vector<const model::Actor*>> order = actor_table_order(doc);
    if (!order.has_value()) return carry<std::vector<ExportedActor>>(order);
    std::unordered_map<u64, std::vector<u64>> stored_shapes_of;   // stored parent -> its stored shape keys
    if (stored_scene(doc) != nullptr) {
        Result<StoredScene> stored = read_stored_scene(doc);
        if (!stored.has_value()) return carry<std::vector<ExportedActor>>(stored);
        Result<LogicalGraph> graph = decode_logical_graph(stored.value().scene.node_graph);
        if (!graph.has_value()) return carry<std::vector<ExportedActor>>(graph);
        for (const LogicalNode& n : graph.value().nodes) {
            if (n.parent && shapelists_array_of(n.type)) stored_shapes_of[*n.parent].push_back(n.key);
        }
    }
    std::unordered_map<u64, u64> nodeid_of;   // actor id -> nodeid
    nodeid_of.reserve(doc.actors.size());
    for (const model::Actor& a : doc.actors) nodeid_of.emplace(static_cast<u64>(a.id), static_cast<u64>(a.nodeid));
    std::vector<ExportedActor> out;
    out.reserve(order.value().size());
    std::unordered_set<u64> owned;
    for (const model::Actor* a : order.value()) {
        ExportedActor e{static_cast<u64>(a->nodeid), std::nullopt, a->transform};
        if (a->parent) {
            if (const auto p = nodeid_of.find(static_cast<u64>(*a->parent)); p != nodeid_of.end()) e.parent_nodeid = p->second;
        }
        owned.clear();
        if (a->scene_node) {
            for (const model::SceneShape& s : a->scene_node->shapes) owned.insert(s.key);
        }
        if (const auto stored = stored_shapes_of.find(e.nodeid); stored != stored_shapes_of.end()) owned.insert(stored->second.begin(), stored->second.end());
        e.source_shapes = std::max(static_cast<u32>(owned.size()), a->scene_node ? a->scene_node->owned_shapes : 0u);
        out.push_back(e);
    }
    return Result<std::vector<ExportedActor>>(std::move(out));
}

Status check_exported_scene(const model::Document& doc, std::span<const u8> scene, std::span<const u8> game_level) {
    Result<std::vector<ExportedActor>> actors = scene_check_actors(doc);
    if (!actors.has_value()) return Status(std::vector<Diagnostic>(actors.diagnostics().begin(), actors.diagnostics().end()));
    return scene_graph_check({scene, actors.value(), game_level, !stock_category4_count(doc).has_value()});
}

namespace {

struct DecorativeOwners {
    std::mutex              lock;
    std::unordered_set<u64> nodeids;
};

DecorativeOwners& decorative_owners() {
    static DecorativeOwners owners;
    return owners;
}

std::optional<u64> parse_nodeid(std::string_view text) {
    int base = 10;
    if (text.size() > 2 && text[0] == '0' && (text[1] == 'x' || text[1] == 'X')) {
        text.remove_prefix(2);
        base = 16;
    }
    u64 value = 0;
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value, base);
    if (error != std::errc{} || end != text.data() + text.size() || text.empty()) return std::nullopt;
    return value;
}

}  // namespace

Status install_decorative_shape_owners(std::string_view tsv) {
    std::unordered_set<u64> parsed;
    bool saw_header = false;
    std::size_t line_no = 0;
    while (!tsv.empty()) {
        const std::size_t eol = tsv.find('\n');
        std::string_view line = tsv.substr(0, eol);
        tsv = eol == std::string_view::npos ? std::string_view{} : tsv.substr(eol + 1);
        ++line_no;
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        if (line.empty() || line.front() == '#') continue;
        const std::size_t tab = line.find('\t');
        const std::string_view first = line.substr(0, tab);
        const std::string_view evidence = tab == std::string_view::npos ? std::string_view{} : line.substr(tab + 1);
        const std::string where = "decorative_shape_owners.tsv line " + std::to_string(line_no) + ": ";
        if (!saw_header) {
            if (first != "nodeid" || evidence.substr(0, evidence.find('\t')) != "evidence") {
                return Status(std::vector<Diagnostic>{blocking("SCN.SHAPES.DECORATIVE_PARSE", where + "the header must be `nodeid<TAB>evidence`")});
            }
            saw_header = true;
            continue;
        }
        const std::optional<u64> nodeid = parse_nodeid(first);
        if (!nodeid) {
            return Status(std::vector<Diagnostic>{blocking("SCN.SHAPES.DECORATIVE_PARSE", where + "'" + std::string(first) + "' is not a nodeid")});
        }
        if (evidence.empty()) {
            return Status(std::vector<Diagnostic>{blocking("SCN.SHAPES.DECORATIVE_PARSE", where + "the row gives no evidence; only measured owners are listed")});
        }
        parsed.insert(*nodeid);
    }
    if (!saw_header && line_no > 0) {
        return Status(std::vector<Diagnostic>{blocking("SCN.SHAPES.DECORATIVE_PARSE", "decorative_shape_owners.tsv has no header row")});
    }
    DecorativeOwners& owners = decorative_owners();
    const std::lock_guard<std::mutex> guard(owners.lock);
    owners.nodeids = std::move(parsed);
    return Status{};
}

Result<bool> shapes_are_decorative(const model::Document& doc, u64 owner_nodeid) {
    const bool live = std::any_of(doc.actors.begin(), doc.actors.end(),
                                  [&](const model::Actor& a) { return static_cast<u64>(a.nodeid) == owner_nodeid; });
    if (!live) return refuse<bool>("SCN.SHAPES.NO_OWNER", "no actor has nodeid " + actor_text(owner_nodeid), actor_subject(owner_nodeid));
    DecorativeOwners& owners = decorative_owners();
    const std::lock_guard<std::mutex> guard(owners.lock);
    return Result<bool>(owners.nodeids.contains(owner_nodeid));
}

std::optional<u8> shapelists_array_of(u32 node_type) {
    switch (node_type) {
    case 7: return u8{0};
    case 8: return u8{1};
    case 9: return u8{2};
    case 10: return u8{3};
    case 6: return u8{4};
    default: return std::nullopt;
    }
}

namespace {

struct RigidMove {   // p' = rot * p + pos
    Quat rot;
    Vec3 pos;
};

Quat multiply(const Quat& a, const Quat& b) {
    return {a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y, a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
            a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w, a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z};
}
Quat conjugate(const Quat& q) { return {-q.x, -q.y, -q.z, q.w}; }
Vec3 rotate(const Quat& q, const Vec3& v) {
    const Quat r = multiply(multiply(q, Quat{v.x, v.y, v.z, 0.f}), conjugate(q));
    return {r.x, r.y, r.z};
}

RigidMove rigid_move(const Trs& from, const Trs& to) {
    const Quat rot = multiply(to.rot, conjugate(from.rot));
    const Vec3 turned = rotate(rot, from.pos);
    return {rot, {to.pos.x - turned.x, to.pos.y - turned.y, to.pos.z - turned.z}};
}

template <class T>
T read_at(std::span<const u8> bytes, std::size_t at) {
    T v;
    std::memcpy(&v, bytes.data() + at, sizeof v);
    return v;
}
template <class T>
void write_at(std::span<u8> bytes, std::size_t at, const T& v) {
    std::memcpy(bytes.data() + at, &v, sizeof v);
}
void move_point(std::span<u8> bytes, std::size_t at, const RigidMove& m) {
    const Vec3 p = rotate(m.rot, read_at<Vec3>(bytes, at));
    write_at(bytes, at, Vec3{p.x + m.pos.x, p.y + m.pos.y, p.z + m.pos.z});
}
void move_direction(std::span<u8> bytes, std::size_t at, const RigidMove& m) {
    write_at(bytes, at, rotate(m.rot, read_at<Vec3>(bytes, at)));
}
void move_rotation(std::span<u8> bytes, std::size_t at, const RigidMove& m) {
    write_at(bytes, at, multiply(m.rot, read_at<Quat>(bytes, at)));
}

// World-space fixed rows, measured against their off-origin owners (FS_K3B.md): point = position; line =
// rotation, position, length; sphere = centre, radius; box = position, rotation, half extents.
void move_fixed_row(u8 array, std::span<u8> row, const RigidMove& m) {
    switch (array) {
    case 0: move_point(row, 0, m); break;
    case 1: move_rotation(row, 0, m); move_point(row, 16, m); break;
    case 2: move_point(row, 0, m); break;
    case 3: move_point(row, 0, m); move_rotation(row, 12, m); break;
    default: break;
    }
}

constexpr u32 kSplineTableStride[4] = {4, 12, 12, 12};   // knots, control points, samples, derivatives
struct PackedTable {
    std::size_t at{};
    u32         count{};
};
// spline_from_packed's layout: u32 degree, knots, control points, u32 form, samples, derivatives; each table
// a u32 count, then its rows.
std::optional<std::array<PackedTable, 4>> packed_spline_tables(std::span<const u8> row) {
    std::array<PackedTable, 4> tables{};
    std::size_t at = 4;
    for (std::size_t t = 0; t < tables.size(); ++t) {
        if (t == 2) at += 4;
        if (at + 4 > row.size()) return std::nullopt;
        const u32 count = read_at<u32>(row, at);
        at += 4;
        if (count > (row.size() - at) / kSplineTableStride[t]) return std::nullopt;
        tables[t] = {at, count};
        at += std::size_t{count} * kSplineTableStride[t];
    }
    if (at != row.size()) return std::nullopt;
    return tables;
}
// Control points and samples are points, derivatives directions, knots parameters. A spline row is in the
// frame of the fixed rows: the engine keeps all five lists in one CShapeCS component block (splines
// at +0x378, stride 0xE8) and reads every kind through the one per-component
// CShapeCS::ComputeToSpaceTransform, with no per-row owner transform. Stock agrees: the
// control points of the off-origin spline owners lie at their owners' world positions (fs_k3b section F).
void move_spline_table(std::size_t t, std::span<u8> bytes, std::size_t at, u32 count, const RigidMove& m) {
    for (u32 i = 0; i < count; ++i) {
        if (t == 1 || t == 2) move_point(bytes, at + std::size_t{i} * 12, m);
        else if (t == 3) move_direction(bytes, at + std::size_t{i} * 12, m);
    }
}

// An owner's scale change since its shapes were captured, applied in the capture frame:
// p -> from.pos + from.rot * (k * inverse(from.rot) * (p - from.pos)), per axis of the owner.
struct ShapeScale {
    Quat rot;
    Vec3 pos;
    Vec3 k;
    bool uniform{};
};

std::optional<ShapeScale> shape_scale(const Trs& from, const Trs& to) {
    const Vec3 k{to.scale.x / from.scale.x, to.scale.y / from.scale.y, to.scale.z / from.scale.z};
    if (!std::isfinite(k.x) || !std::isfinite(k.y) || !std::isfinite(k.z)) return std::nullopt;
    constexpr f32 kTolerance = 1e-5f;
    const f32 largest = std::max({std::fabs(k.x), std::fabs(k.y), std::fabs(k.z)});
    const bool uniform = std::fabs(k.x - k.y) <= kTolerance * largest && std::fabs(k.x - k.z) <= kTolerance * largest;
    return ShapeScale{from.rot, from.pos, k, uniform};
}
Vec3 scale_local(const ShapeScale& s, const Vec3& v) {
    const Vec3 local = rotate(conjugate(s.rot), v);
    return rotate(s.rot, Vec3{local.x * s.k.x, local.y * s.k.y, local.z * s.k.z});
}
void scale_point(std::span<u8> bytes, std::size_t at, const ShapeScale& s) {
    const Vec3 p = read_at<Vec3>(bytes, at);
    const Vec3 d = scale_local(s, Vec3{p.x - s.pos.x, p.y - s.pos.y, p.z - s.pos.z});
    write_at(bytes, at, Vec3{s.pos.x + d.x, s.pos.y + d.y, s.pos.z + d.z});
}
void scale_direction(std::span<u8> bytes, std::size_t at, const ShapeScale& s) {
    write_at(bytes, at, scale_local(s, read_at<Vec3>(bytes, at)));
}

// A sphere's radius and a line's length are one number, so they follow only an even scale; a box's half
// extents follow any scale along axes the box shares with its owner. Returns why the row cannot follow.
std::string scale_fixed_row(u8 array, std::span<u8> row, const ShapeScale& s) {
    const f32 even = std::fabs(s.k.x);
    switch (array) {
    case 0: scale_point(row, 0, s); return {};
    case 1:
        if (!s.uniform) return "a line has one length, so give its owner the same scale on x, y and z";
        if (s.k.x < 0.f) return "a line cannot be mirrored, so give its owner a positive scale";
        scale_point(row, 16, s);
        write_at(row, 28, read_at<f32>(row, 28) * even);
        return {};
    case 2:
        if (!s.uniform) return "a sphere has one radius, so give its owner the same scale on x, y and z";
        scale_point(row, 0, s);
        write_at(row, 12, read_at<f32>(row, 12) * even);
        return {};
    case 3: {
        Vec3 grow{even, even, even};
        if (!s.uniform) {
            const Quat relative = multiply(conjugate(s.rot), read_at<Quat>(row, 12));
            const Vec3 box_axes[3] = {{1.f, 0.f, 0.f}, {0.f, 1.f, 0.f}, {0.f, 0.f, 1.f}};
            const f32 owner_k[3] = {std::fabs(s.k.x), std::fabs(s.k.y), std::fabs(s.k.z)};
            f32 per_axis[3];
            for (int i = 0; i < 3; ++i) {
                const Vec3 a = rotate(relative, box_axes[i]);
                const f32 along[3] = {std::fabs(a.x), std::fabs(a.y), std::fabs(a.z)};
                const std::size_t j = static_cast<std::size_t>(std::max_element(along, along + 3) - along);
                if (along[j] < 1.f - 1e-4f) {
                    return "a box turned against its owner's axes would shear under an uneven scale, so give the owner the same "
                           "scale on x, y and z";
                }
                per_axis[i] = owner_k[j];
            }
            grow = {per_axis[0], per_axis[1], per_axis[2]};
        }
        scale_point(row, 0, s);
        const Vec3 half = read_at<Vec3>(row, 28);
        write_at(row, 28, Vec3{half.x * grow.x, half.y * grow.y, half.z * grow.z});
        return {};
    }
    default: return {};
    }
}
void scale_spline_table(std::size_t t, std::span<u8> bytes, std::size_t at, u32 count, const ShapeScale& s) {
    for (u32 i = 0; i < count; ++i) {
        if (t == 1 || t == 2) scale_point(bytes, at + std::size_t{i} * 12, s);
        else if (t == 3) scale_direction(bytes, at + std::size_t{i} * 12, s);
    }
}

// Applies `fixed` (array, row -> why not) and `spline` (table, bytes, at, count) to one owned shape: its
// SShapeLists row and the copy of the row its +872 entry holds (the object after an 8-byte prefix for a fixed
// row, the four arrays for a spline). Returns why it cannot, empty once done; an entry that does not hold the
// row where measured is never changed blind.
template <class Fixed, class Spline>
std::string edit_shape(ShapeRef& shape, Fixed fixed, Spline spline) {
    constexpr std::size_t kObjectPrefix = 8;
    const u8 array = shape.shapelists_array;
    std::span<u8> row(shape.geometry);
    if (array < 4) {
        if (row.size() != kFixedShapeStride[array]) return "its geometry is not a row of its SShapeLists array";
        if (shape.shape_list_entry) {
            std::vector<u8>& object = shape.shape_list_entry->object;
            if (object.size() < kObjectPrefix + row.size()
                || !std::equal(row.begin(), row.end(), object.begin() + kObjectPrefix)) {
                return "its +872 entry object does not hold the row where measured";
            }
            if (std::string why = fixed(array, std::span<u8>(object).subspan(kObjectPrefix, row.size())); !why.empty()) return why;
        }
        return fixed(array, row);
    }
    if (array == 4) {
        const std::optional<std::array<PackedTable, 4>> tables = packed_spline_tables(row);
        if (!tables) return "its spline row is malformed";
        if (shape.shape_list_entry) {
            std::vector<ShapeListArray>& arrays = shape.shape_list_entry->spline_arrays;
            if (arrays.size() != tables->size()) return "its +872 spline entry does not hold the row's four tables";
            for (std::size_t t = 0; t < arrays.size(); ++t) {
                const PackedTable& table = (*tables)[t];
                const std::size_t bytes = std::size_t{table.count} * kSplineTableStride[t];
                if (arrays[t].stride != kSplineTableStride[t] || arrays[t].count != table.count
                    || !std::equal(arrays[t].rows.begin(), arrays[t].rows.end(), row.begin() + static_cast<std::ptrdiff_t>(table.at),
                                   row.begin() + static_cast<std::ptrdiff_t>(table.at + bytes))) {
                    return "its +872 spline entry does not hold the row's four tables";
                }
            }
            for (std::size_t t = 0; t < arrays.size(); ++t) spline(t, std::span<u8>(arrays[t].rows), 0, arrays[t].count);
        }
        for (std::size_t t = 0; t < tables->size(); ++t) spline(t, row, (*tables)[t].at, (*tables)[t].count);
        return {};
    }
    return "convex hull rows have no measured layout (no stock level holds one)";
}

std::string move_shape(ShapeRef& shape, const RigidMove& m) {
    return edit_shape(
        shape, [&m](u8 array, std::span<u8> row) { move_fixed_row(array, row, m); return std::string{}; },
        [&m](std::size_t t, std::span<u8> bytes, std::size_t at, u32 count) { move_spline_table(t, bytes, at, count, m); });
}

std::string scale_shape(ShapeRef& shape, const ShapeScale& s) {
    return edit_shape(
        shape, [&s](u8 array, std::span<u8> row) { return scale_fixed_row(array, row, s); },
        [&s](std::size_t t, std::span<u8> bytes, std::size_t at, u32 count) { scale_spline_table(t, bytes, at, count, s); });
}

Diagnostic partly_follows(u64 shape, u64 owner, const std::string& why) {
    Diagnostic d = blocking("SCN.SHAPES.PARTLY_FOLLOWS",
        "shape " + node_text(shape) + " of actor " + actor_text(owner) + " cannot fully follow it: " + why, actor_subject(owner));
    d.severity = Severity::Warning;
    return d;
}

}  // namespace

Result<std::vector<ShapeRef>> place_owned_shapes(const model::Actor& actor) {
    std::vector<ShapeRef> placed;
    if (!actor.scene_node) return placed;
    const model::SceneNode& node = *actor.scene_node;
    const std::string owner = actor_text(static_cast<u64>(actor.nodeid));
    // Bitwise: an owner at its capture pose keeps its geometry bytes exactly (no float round trip).
    const bool scaled = std::memcmp(&actor.transform.scale, &node.ref_pose.scale, sizeof(Vec3)) != 0;
    const std::optional<ShapeScale> scale = scaled ? shape_scale(node.ref_pose, actor.transform) : std::nullopt;
    std::vector<Diagnostic> partly;
    const bool moved = std::memcmp(&actor.transform.rot, &node.ref_pose.rot, sizeof(Quat)) != 0
                       || std::memcmp(&actor.transform.pos, &node.ref_pose.pos, sizeof(Vec3)) != 0;
    const RigidMove move = rigid_move(node.ref_pose, actor.transform);
    for (const model::SceneShape& shape : node.shapes) {
        const std::optional<u8> array = shapelists_array_of(shape.node_type);
        if (!array) {
            return refuse<std::vector<ShapeRef>>("SCN.SHAPES.NODE_TYPE",
                "actor " + owner + " owns shape " + node_text(shape.key) + " of node type " + std::to_string(shape.node_type)
                    + ", which no SShapeLists array holds (6-10 only)", actor_subject(static_cast<u64>(actor.nodeid)));
        }
        ShapeRef ref;
        ref.key = shape.key;
        ref.map1_key = shape.map1_key;
        ref.node_type = shape.node_type;
        ref.shapelists_array = *array;
        ref.geometry = shape.geometry;
        ref.map1_position = shape.map1_position;
        if (!shape.shape_list_entry.empty()) {
            Result<ShapeListEntry> entry = decode_shape_list_entry(shape.shape_list_entry);
            if (!entry.has_value()) return carry<std::vector<ShapeRef>>(entry);
            ref.shape_list_entry = std::move(entry.value());
        }
        // Scaled in the capture frame first, then carried rigidly to where the owner stands.
        if (scaled) {
            const std::string why = scale ? scale_shape(ref, *scale) : "it was captured at a zero scale";
            if (!why.empty()) partly.push_back(partly_follows(shape.key, static_cast<u64>(actor.nodeid), why));
        }
        if (moved) {
            const std::string why = move_shape(ref, move);
            if (!why.empty()) {
                return refuse<std::vector<ShapeRef>>("SCN.SHAPES.MOVED",
                    "actor " + owner + " stands away from the pose its shape " + node_text(shape.key) + " was captured at, and "
                        + why + ", so move it back or re-import", actor_subject(static_cast<u64>(actor.nodeid)));
            }
        }
        placed.push_back(std::move(ref));
    }
    Result<std::vector<ShapeRef>> out(std::move(placed));
    for (Diagnostic& d : partly) out.add(std::move(d));
    return out;
}

Result<ShapeSet> compose_shape_set_from(const model::Document& doc, std::vector<ShapeRef> stored) {
    std::vector<ShapeRef>   owned;
    std::vector<Diagnostic> partly;
    // Canonical order fixes each owned shape's SShapeLists index however the session ordered its actors.
    for (const model::Actor* owner_actor : model::actors_in_canonical_order(doc)) {
        if (!owner_actor->scene_node || owner_actor->scene_node->shapes.empty()) continue;
        Result<std::vector<ShapeRef>> placed = place_owned_shapes(*owner_actor);
        if (!placed.has_value()) return carry<ShapeSet>(placed);
        partly.insert(partly.end(), placed.diagnostics().begin(), placed.diagnostics().end());
        for (ShapeRef& ref : placed.value()) owned.push_back(std::move(ref));
    }
    // A stored shape under an owned shape's key is that shape left behind by a deleted owner (a stored node is
    // never an owned one, G1); the owned one takes its place and index, so a re-added owner restores the stores.
    std::unordered_map<u64, std::size_t> owned_at;
    for (std::size_t i = 0; i < owned.size(); ++i) owned_at.emplace(owned[i].key, i);
    std::vector<bool> placed(owned.size(), false);
    ShapeSet set;
    set.shapes.reserve(stored.size() + owned.size());
    for (ShapeRef& shape : stored) {
        const auto it = owned_at.find(shape.key);
        if (it == owned_at.end() || placed[it->second]) {
            set.shapes.push_back(std::move(shape));
            continue;
        }
        if (owned[it->second].shapelists_array != shape.shapelists_array) {
            return refuse<ShapeSet>("SCN.SHAPES.DUPLICATE_KEY",
                "shape " + node_text(shape.key) + " is both a stored shape and an actor's shape of another kind", node_subject(shape.key));
        }
        placed[it->second] = true;
        set.shapes.push_back(std::move(owned[it->second]));
    }
    for (std::size_t i = 0; i < owned.size(); ++i) {
        if (!placed[i]) set.shapes.push_back(std::move(owned[i]));
    }
    std::unordered_set<u64> keys;
    std::array<u32, 6> next_index{};
    for (ShapeRef& shape : set.shapes) {
        if (!keys.insert(shape.key).second) {
            return refuse<ShapeSet>("SCN.SHAPES.DUPLICATE_KEY",
                "two shapes share the key " + node_text(shape.key) + "; every shape store addresses a shape by it", node_subject(shape.key));
        }
        if (shape.shapelists_array >= next_index.size()) {
            return refuse<ShapeSet>("SCN.SHAPES.NODE_TYPE", "shape " + node_text(shape.key) + " names no SShapeLists array", node_subject(shape.key));
        }
        shape.index = next_index[shape.shapelists_array]++;
    }
    Result<ShapeSet> out(std::move(set));
    for (Diagnostic& d : partly) out.add(std::move(d));
    return out;
}

namespace {

struct MovedActor {
    const model::Actor* actor{};
    Trs                 from;   // where it stood at import, and where the stored scene's shapes still are
};

std::unordered_map<u64, MovedActor> moved_since_import(const model::Document& doc, const ImportPoses& poses) {
    std::unordered_map<u64, const Trs*> pose_of;
    pose_of.reserve(poses.size());
    for (const auto& [nodeid, pose] : poses) pose_of.emplace(nodeid, &pose);
    std::unordered_map<u64, MovedActor> moved;
    for (const model::Actor& a : doc.actors) {
        const auto pose = pose_of.find(static_cast<u64>(a.nodeid));
        if (pose != pose_of.end() && std::memcmp(&a.transform, pose->second, sizeof(Trs)) != 0) moved.emplace(pose->first, MovedActor{&a, *pose->second});
    }
    return moved;
}

}  // namespace

std::unordered_map<u64, u64> single_shape_owners(const model::Document& doc, const LogicalGraph& graph, std::span<const ShapeRef> shapes) {
    std::unordered_set<u64> keys, placed_by_hand, live;
    for (const ShapeRef& s : shapes) keys.insert(s.key);
    std::unordered_map<u64, std::unordered_set<u64>> owners;
    for (const model::Actor& a : doc.actors) {
        const u64 nodeid = static_cast<u64>(a.nodeid);
        live.insert(nodeid);
        for (const model::ComponentInstance& c : a.components) {
            const bool detail_zone = kits::cr_type_name(c.system).starts_with("CComponentLODZoneCR");
            for (const auto& [field, value] : c.fields) {
                const auto* sym = std::get_if<Symbol64>(&value.v);
                if (sym == nullptr) continue;
                if (detail_zone) placed_by_hand.insert(static_cast<u64>(*sym));
                if (keys.contains(static_cast<u64>(*sym))) owners[static_cast<u64>(*sym)].insert(nodeid);
            }
        }
    }
    for (const LogicalNode& n : graph.nodes)
        if (n.parent && live.contains(*n.parent) && keys.contains(n.key)) owners[n.key].insert(*n.parent);
    std::unordered_map<u64, u64> single;
    for (const ShapeRef& s : shapes) {
        const auto own = owners.find(s.key);
        if (own == owners.end() || own->second.size() != 1 || placed_by_hand.contains(s.key) || placed_by_hand.contains(s.map1_key)) continue;
        single.emplace(s.key, *own->second.begin());
    }
    return single;
}

namespace {

// Carries every moved object's stored shapes to where it stands. A shape that can't follow is reported and
// exported as far as it could follow, never refused: such a map exported before shapes followed at all.
Status carry_stored_shapes(const model::Document& doc, const StoredScene& stored, std::vector<ShapeRef>& shapes) {
    const auto failure = [](const auto& result) { return Status(std::vector<Diagnostic>(result.diagnostics().begin(), result.diagnostics().end())); };
    const auto moved = moved_since_import(doc, stored.model.import_poses);
    if (moved.empty()) return Status{};
    const SceneResource& scene = stored.scene;
    Result<LogicalGraph> graph = decode_logical_graph(scene.node_graph);
    if (!graph.has_value()) return failure(graph);
    std::unordered_map<u64, const MovedActor*> owner_of;
    for (const auto& [key, owner] : single_shape_owners(doc, graph.value(), shapes))
        if (const auto it = moved.find(owner); it != moved.end()) owner_of.emplace(key, &it->second);
    if (owner_of.empty()) return Status{};
    Result<ShapeList> list = decode_shape_list(scene.block_872);
    if (!list.has_value()) return failure(list);
    std::unordered_map<u64, ShapeListEntry*> entry_of;
    for (ShapeListEntry& e : list.value().shapes) entry_of.emplace(e.key, &e);

    Status status;
    for (ShapeRef& shape : shapes) {
        const auto owner = owner_of.find(shape.key);
        if (owner == owner_of.end()) continue;
        const auto& [actor, from] = *owner->second;
        const model::Actor& a = *actor;
        if (const auto entry = entry_of.find(shape.key); entry != entry_of.end()) shape.shape_list_entry = std::move(*entry->second);
        std::string why;
        if (std::memcmp(&a.transform.scale, &from.scale, sizeof(Vec3)) != 0) {
            const std::optional<ShapeScale> scale = shape_scale(from, a.transform);
            why = scale ? scale_shape(shape, *scale) : "it was captured at a zero scale";
        }
        if (const std::string stays = move_shape(shape, rigid_move(from, a.transform)); !stays.empty()) why = stays;
        if (!why.empty()) status.add(partly_follows(shape.key, static_cast<u64>(a.nodeid), why));
    }
    return status;
}

}  // namespace

bool stored_shapes_may_move(const model::Document& doc) {
    const model::OpaqueBody* body = stored_scene(doc);
    if (body == nullptr) return false;
    const Result<ImportPoses> poses = scene_import_poses_from_body(*body);
    return poses.has_value() && !moved_since_import(doc, poses.value()).empty();
}

Result<ShapeSet> compose_shape_set(const model::Document& doc) {
    if (stored_scene(doc) == nullptr) return compose_shape_set_from(doc, {});
    Result<StoredScene> stored = read_stored_scene(doc);
    if (!stored.has_value()) return carry<ShapeSet>(stored);
    Result<std::vector<ShapeRef>> shapes = shape_refs_from_scene_shape_lists(stored.value().scene.shape_lists);
    if (!shapes.has_value()) return carry<ShapeSet>(shapes);
    const Status carried = carry_stored_shapes(doc, stored.value(), shapes.value());
    if (!carried.ok()) return Result<ShapeSet>(std::vector<Diagnostic>(carried.diagnostics().begin(), carried.diagnostics().end()));
    Result<ShapeSet> set = compose_shape_set_from(doc, std::move(shapes.value()));
    for (const Diagnostic& d : carried.diagnostics()) set.add(d);
    return set;
}

std::vector<std::size_t> map1_order(const ShapeSet& set, u8 shapelists_array) {
    std::vector<std::size_t> order;
    for (std::size_t i = 0; i < set.shapes.size(); ++i) {
        if (set.shapes[i].shapelists_array == shapelists_array) order.push_back(i);
    }
    std::stable_sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) {
        const ShapeRef& x = set.shapes[a];
        const ShapeRef& y = set.shapes[b];
        if (x.map1_key != y.map1_key) return signed_less(x.map1_key, y.map1_key);
        if (x.map1_position.has_value() != y.map1_position.has_value()) return x.map1_position.has_value();
        if (x.map1_position && *x.map1_position != *y.map1_position) return *x.map1_position < *y.map1_position;
        return x.index < y.index;
    });
    return order;
}

}  // namespace echo::codecs
