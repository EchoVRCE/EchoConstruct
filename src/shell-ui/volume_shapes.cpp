#include <ui/volume_shapes.hpp>

#include <echo/codecs/game_level_shapes.hpp>
#include <echo/codecs/scene_emit.hpp>
#include <echo/codecs/scene_graph.hpp>
#include <echo/codecs/shape_list_entry.hpp>
#include <echo/document-model/kit_place.hpp>
#include <echo/persistence/kit_insert.hpp>
#include <echo/persistence/scene_rows.hpp>

#include <algorithm>
#include <cstring>
#include <optional>
#include <unordered_set>
#include <utility>

namespace echo::ui {
namespace {

// A fixed SShapeLists row's +872 copy sits in the entry's object after this prefix (scene_graph.cpp move_shape).
constexpr std::size_t kEntryObjectPrefix = 8;

Result<persist::AuthoredCommand> refused(std::string code, std::string message) {
    return Result<persist::AuthoredCommand>(std::vector<Diagnostic>{{Severity::Blocking, std::move(code), std::move(message), {}, {}}});
}

template <class T>
Status status_of(const Result<T>& r) {
    Status status;
    for (const Diagnostic& d : r.diagnostics()) status.add(d);
    return status;
}

// Writes `row` into the entry's copy of `old_row`; false when the copy is not where it is measured.
bool rewrite_entry_copy(std::vector<u8>& entry_bytes, std::span<const u8> old_row, std::span<const u8> row) {
    if (entry_bytes.empty()) return true;   // no +872 entry yet: the export derives it from the geometry
    Result<codecs::ShapeListEntry> entry = codecs::decode_shape_list_entry(entry_bytes);
    if (!entry.has_value()) return false;
    std::vector<u8>& object = entry.value().object;
    if (object.size() < kEntryObjectPrefix + old_row.size() || row.size() != old_row.size()
        || std::memcmp(object.data() + kEntryObjectPrefix, old_row.data(), old_row.size()) != 0) {
        return false;
    }
    std::memcpy(object.data() + kEntryObjectPrefix, row.data(), row.size());
    Result<std::vector<u8>> encoded = codecs::encode_shape_list_entry(entry.value());
    if (!encoded.has_value()) return false;
    entry_bytes = std::move(encoded.value());
    return true;
}

void collect_named_symbols(std::span<const model::ComponentInstance> components, std::unordered_set<u64>& out) {
    for (const model::ComponentInstance& c : components)
        for (const auto& [field, value] : c.fields)
            if (const auto* sym = std::get_if<Symbol64>(&value.v)) out.insert(static_cast<u64>(*sym));
}

}  // namespace

void owned_volume_shapes(const model::Actor& actor, std::vector<OwnedShape>& out) {
    out.clear();
    if (!actor.scene_node) return;
    const model::SceneNode&   node = *actor.scene_node;
    const kits::KitPlacement place = kits::kit_placement(node.ref_pose, actor.transform);
    for (const model::SceneShape& shape : node.shapes) {
        const std::optional<u8> array = codecs::shapelists_array_of(shape.node_type);
        if (!array) continue;
        if (std::optional<Obb> box = zone_box_of(*array, shape.geometry)) {
            out.push_back({shape.key, *array, {kits::place_point(place, box->pos), kits::place_rotation(place, box->rot), box->half}, {}});
        } else if (std::optional<ZoneSphere> sphere = zone_sphere_of(*array, shape.geometry)) {
            out.push_back({shape.key, *array, {}, {kits::place_point(place, sphere->centre), sphere->radius}});
        }
    }
}

Result<persist::AuthoredCommand> author_owned_shape(const model::Actor& actor, const OwnedShape& next, std::string label) {
    if (!actor.scene_node) return refused("UI.VOLUME_SHAPE.NONE", "This object owns no shapes.");
    model::SceneNode node = *actor.scene_node;
    const auto shape = std::find_if(node.shapes.begin(), node.shapes.end(), [&](const model::SceneShape& s) { return s.key == next.key; });
    if (shape == node.shapes.end()) return refused("UI.VOLUME_SHAPE.NONE", "This object no longer owns that shape.");
    if (codecs::shapelists_array_of(shape->node_type) != std::optional<u8>(next.array)) {
        return refused("UI.VOLUME_SHAPE.KIND", "That shape is not a " + std::string(next.array == kZoneBoxArray ? "box." : "sphere."));
    }
    // World back into the frame the geometry is stored in.
    const kits::KitPlacement back = kits::kit_placement(actor.transform, node.ref_pose);
    std::vector<u8> row;
    if (next.array == kZoneBoxArray) {
        const Vec3 half{std::max(0.f, next.box.half.x), std::max(0.f, next.box.half.y), std::max(0.f, next.box.half.z)};
        row = zone_box_row(shape->geometry, Obb{kits::place_point(back, next.box.pos), kits::place_rotation(back, next.box.rot), half});
    } else {
        row = zone_sphere_row(shape->geometry, ZoneSphere{kits::place_point(back, next.sphere.centre), std::max(0.f, next.sphere.radius)});
    }
    if (row.size() != shape->geometry.size()) return refused("UI.VOLUME_SHAPE.ROW", "That shape's stored row is too short to edit.");
    if (!rewrite_entry_copy(shape->shape_list_entry, shape->geometry, row)) {
        return refused("UI.VOLUME_SHAPE.ENTRY", "That shape's shape-list record does not hold its geometry where expected, so it is "
                                                "not edited (the export would write two different shapes).");
    }
    shape->geometry = std::move(row);
    return persist::author_set_scene_node(actor.id, actor.nodeid, std::move(node), actor.scene_node, std::move(label));
}

Status attach_template_shapes(const model::Document& source, const model::Actor& example, persist::ActorTemplate& tmpl) {
    std::optional<model::SceneNode> node = example.scene_node;
    if (node && node->shapes.empty()) {
        Result<codecs::LiftedShapes> lifted = codecs::lift_actor_shapes(source, static_cast<u64>(example.nodeid));
        if (!lifted.has_value()) return status_of(lifted);
        node->shapes = std::move(lifted.value().shapes);
        node->ref_pose = lifted.value().ref_pose;
        node->owned_shapes = static_cast<u32>(node->shapes.size());
    }

    // Root shapes the kept components name: stored shapes that lift as root shapes (shapes another actor owns refuse
    // GLR.LIFT, and are not this object's to carry).
    std::unordered_set<u64> named;
    collect_named_symbols(tmpl.components, named);
    if (node) {
        for (const model::SceneShape& s : node->shapes) named.erase(s.key);
    }
    std::vector<u64> roots;
    if (!named.empty()) {
        Result<codecs::ShapeSet> stored = codecs::stored_shape_set(source);
        if (!stored.has_value()) return status_of(stored);
        for (const codecs::ShapeRef& ref : stored.value().shapes) {
            if (!named.contains(ref.key)) continue;
            const u64 key = ref.key;
            if (codecs::lift_root_shapes(source, std::span<const u64>(&key, 1)).has_value()) roots.push_back(key);
        }
    }
    if (!roots.empty()) {
        persist::ShapeKeyPool keep_keys;   // empty: every key is kept here and claimed against the target at placement
        Status carried = persist::carry_root_shapes(source, roots, static_cast<u64>(example.nodeid), node, tmpl.components, keep_keys);
        if (!carried.ok()) return carried;
    }
    if (node && !node->shapes.empty()) tmpl.scene_node = std::move(node);
    return Status{};
}

}  // namespace echo::ui
