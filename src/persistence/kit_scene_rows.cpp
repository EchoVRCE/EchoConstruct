// The kit compound's scene step (plan
// §4.2a, §10.5): every scene-block member's SceneNode, its shapes included, carried into the target.
#include <echo/persistence/kit_insert.hpp>

#include <echo/codecs/game_level_shapes.hpp>
#include <echo/codecs/placement_model.hpp>
#include <echo/codecs/shape_list_entry.hpp>
#include <echo/document-model/command_stack.hpp>

#include <cstdio>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace echo::persist {
namespace {

u64 mix64(u64 x) {
    x += 0x9E3779B97F4A7C15ull;
    x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ull;
    x = (x ^ (x >> 27)) * 0x94D049BB133111EBull;
    return x ^ (x >> 31);
}

std::string hex16(u64 v) {
    char text[17];
    std::snprintf(text, sizeof text, "%016llx", static_cast<unsigned long long>(v));
    return text;
}

using SharedParents = std::shared_ptr<const StoredParents>;

Result<SharedParents> read_stored_parents(const model::Document& doc) {
    Result<StoredParents> read = codecs::stored_node_parents(doc);
    if (!read.has_value()) return std::vector<Diagnostic>(read.diagnostics().begin(), read.diagnostics().end());
    return SharedParents(std::make_shared<const StoredParents>(std::move(read.value())));
}

// Pasting many objects asks for the same scene once per object.
Result<SharedParents> stored_parents_of(const model::Document& doc) {
    struct Last {
        std::mutex            mutex;
        model::LiveGeneration read_at;
        SharedParents         parents;
    };
    static Last& last = *new Last;   // never destroyed, like the live-index registry
    const auto scene = static_cast<ResourceNameHash>(static_cast<u64>(rad_hash(codecs::scene_emitter().type_name)));
    const std::optional<model::LiveGeneration> now = model::live_resource_generation(doc, {model::ResourceKind::Opaque, scene});
    if (!now) return read_stored_parents(doc);
    const std::lock_guard lock(last.mutex);
    if (!last.parents || last.read_at.stack != now->stack || last.read_at.generation != now->generation) {
        Result<SharedParents> read = read_stored_parents(doc);
        if (!read.has_value()) return read;
        last.parents = std::move(read.value());
        last.read_at = *now;
    }
    return last.parents;
}

}  // namespace

// The +2008 rows are derived from each actor's scene node since SG-REBUILD, and every scene-block member
// enters with its node (kit_member_scene_node), so a scene_rows owner needs no edit of its own.
Result<std::vector<AuthoredCommand>> kit_scene_rows_step(const model::Document&, std::span<const u64>,
                                                         std::span<const PlacedMember>) {
    return Result<std::vector<AuthoredCommand>>(std::vector<AuthoredCommand>{});
}

Result<ShapeKeyPool> shape_key_pool(const model::Document& target, const std::unordered_set<u64>& co_loaded) {
    ShapeKeyPool pool;
    pool.co_loaded = co_loaded;
    pool.taken.reserve(target.actors.size() * 2);
    for (const model::Actor& a : target.actors) {
        pool.taken.insert(static_cast<u64>(a.nodeid));
        if (!a.scene_node) continue;
        for (const model::SceneShape& s : a.scene_node->shapes) pool.taken.insert(s.key);
    }
    Result<SharedParents> stored = stored_parents_of(target);
    if (stored.has_value()) {
        pool.stored_parent = std::move(stored.value());
        return Result<ShapeKeyPool>(std::move(pool));
    }
    // A level made from scratch holds no stored scene, so nothing is stored to clash with.
    for (const Diagnostic& d : stored.diagnostics()) {
        if (d.code != "GLR.NO_SCENE") return Result<ShapeKeyPool>(std::vector<Diagnostic>(stored.diagnostics().begin(), stored.diagnostics().end()));
    }
    return Result<ShapeKeyPool>(std::move(pool));
}

Status claim_shape_key(model::SceneShape& shape, u64 placed_nodeid, ShapeKeyPool& pool) {
    const StoredParents& stored_parent = *pool.stored_parent;
    const auto           stored = stored_parent.find(shape.key);
    // A stored shape whose stored owner is this very nodeid was left by that owner's delete; re-adding the
    // owner takes it back under its own key (compose_shape_set_from), so the level's stores return to stock.
    const bool orphan_of_this = stored != stored_parent.end() && stored->second == placed_nodeid;
    // Its stock key, then, even should a co-loaded level hold it too: stock clashes alike.
    const bool keeps = orphan_of_this || !(pool.taken.contains(shape.key) || pool.co_loaded.contains(shape.key)
                                           || stored != stored_parent.end());
    if (!keeps) {
        u64 key = shape.key ^ placed_nodeid;
        do key = mix64(key);
        while (key == 0 || pool.taken.contains(key) || stored_parent.contains(key) || pool.co_loaded.contains(key));
        if (!shape.shape_list_entry.empty()) {
            Result<codecs::ShapeListEntry> entry = codecs::decode_shape_list_entry(shape.shape_list_entry);
            if (!entry.has_value()) return Status(std::vector<Diagnostic>(entry.diagnostics().begin(), entry.diagnostics().end()));
            entry.value().key = key;
            Result<std::vector<u8>> bytes = codecs::encode_shape_list_entry(entry.value());
            if (!bytes.has_value()) return Status(std::vector<Diagnostic>(bytes.diagnostics().begin(), bytes.diagnostics().end()));
            shape.shape_list_entry = std::move(bytes.value());
        }
        shape.key = key;
    }
    pool.taken.insert(shape.key);
    return Status{};
}

Result<std::optional<model::SceneNode>> CopiedShapes::node_of(const model::Actor& actor) {
    std::optional<model::SceneNode> node = actor.scene_node;
    if (!node) return node;
    node->w48_stock.reset();
    if (node->shapes.empty()) {
        if (!stored_) {
            Result<std::unordered_map<u64, codecs::LiftedShapes>> lifted = codecs::lift_shapes_to_copy(level_);
            if (!lifted.has_value()) return std::vector<Diagnostic>(lifted.diagnostics().begin(), lifted.diagnostics().end());
            stored_ = std::move(lifted.value());
        }
        const auto own = stored_->find(static_cast<u64>(actor.nodeid));
        if (own == stored_->end()) return std::optional<model::SceneNode>{};
        node->ref_pose = own->second.ref_pose;
        node->shapes = own->second.shapes;
    }
    node->owned_shapes = static_cast<u32>(node->shapes.size());
    return node;
}

Status carry_root_shapes(const model::Document& source, std::span<const u64> root_shapes, u64 placed_nodeid,
                         std::optional<model::SceneNode>& node, std::vector<model::ComponentInstance>& components, ShapeKeyPool& pool) {
    const auto named = [&](u64 key) {
        for (const model::ComponentInstance& c : components)
            for (const auto& [field, value] : c.fields)
                if (const auto* sym = std::get_if<Symbol64>(&value.v); sym != nullptr && static_cast<u64>(*sym) == key) return true;
        return false;
    };
    std::vector<u64> keys;
    for (const u64 key : root_shapes)
        if (named(key)) keys.push_back(key);
    if (keys.empty()) return Status{};
    if (!node) {
        return Status({{Severity::Blocking, "KIT.ROOT_SHAPE", "Object " + hex16(placed_nodeid) + " names the zone " + hex16(keys.front())
                        + " but has no scene node to carry it on, so the zone cannot be copied.", hex16(placed_nodeid), {}}});
    }
    Result<std::vector<model::SceneShape>> lifted = codecs::lift_root_shapes(source, keys);
    if (!lifted.has_value()) return Status(std::vector<Diagnostic>(lifted.diagnostics().begin(), lifted.diagnostics().end()));
    for (model::SceneShape& shape : lifted.value()) {
        const u64 stock_key = shape.key;
        Status claimed = claim_shape_key(shape, placed_nodeid, pool);
        if (!claimed.ok()) return claimed;
        if (shape.key != stock_key) {
            for (model::ComponentInstance& c : components)
                for (auto& [field, value] : c.fields)
                    if (auto* sym = std::get_if<Symbol64>(&value.v); sym != nullptr && static_cast<u64>(*sym) == stock_key)
                        *sym = static_cast<Symbol64>(shape.key);
        }
        node->shapes.push_back(std::move(shape));
        ++node->owned_shapes;
    }
    return Status{};
}

Result<model::SceneNode> kit_member_scene_node(const model::Document& source, const model::SceneNode& source_node,
                                               u64 source_nodeid, u64 placed_nodeid, ShapeKeyPool& pool) {
    Result<codecs::LiftedShapes> lifted = codecs::lift_actor_shapes(source, source_nodeid);
    if (!lifted.has_value()) return Result<model::SceneNode>(std::vector<Diagnostic>(lifted.diagnostics().begin(), lifted.diagnostics().end()));
    return kit_member_scene_node(source_node, std::move(lifted.value()), placed_nodeid, pool);
}

Result<model::SceneNode> kit_member_scene_node(const model::SceneNode& source_node, codecs::LiftedShapes lifted, u64 placed_nodeid,
                                               ShapeKeyPool& pool) {
    model::SceneNode node = source_node;
    node.w48_stock.reset();
    node.shapes.clear();
    node.ref_pose = lifted.ref_pose;
    node.owned_shapes = static_cast<u32>(lifted.shapes.size());
    pool.taken.insert(placed_nodeid);
    for (model::SceneShape& shape : lifted.shapes) {
        Status claimed = claim_shape_key(shape, placed_nodeid, pool);
        if (!claimed.ok()) return Result<model::SceneNode>(std::vector<Diagnostic>(claimed.diagnostics().begin(), claimed.diagnostics().end()));
        node.shapes.push_back(std::move(shape));
    }
    return Result<model::SceneNode>(std::move(node));
}

}  // namespace echo::persist
