#include <echo/codecs/game_level_shapes.hpp>
#include <echo/codecs/placement_model.hpp>
#include <echo/codecs/scene_graph.hpp>
#include <echo/codecs/scene_resource.hpp>
#include <echo/codecs/shape_list.hpp>
#include <echo/foundation/keys.hpp>
#include <ui/controller.hpp>

#include <array>
#include <unordered_set>

namespace echo::ui {
namespace {

const model::Resource* stored_scene(const model::Document& doc) {
    const auto name = static_cast<ResourceNameHash>(static_cast<u64>(rad_hash(codecs::scene_emitter().type_name)));
    const model::Resource* scene = nullptr;
    for (const model::Resource& res : doc.resources) {
        if (res.kind == model::ResourceKind::Opaque && res.name == name) scene = &res;
    }
    return scene;
}

Status refusal(std::string code, std::string message) {
    Status status;
    status.add({Severity::Blocking, std::move(code), std::move(message), {}, {}});
    return status;
}

template <class T>
Status failure_of(const Result<T>& r) {
    Status status;
    for (const Diagnostic& d : r.diagnostics()) status.add(d);
    return status;
}

}  // namespace

Status EditorController::set_level_shape_row(u64 shape_key, std::span<const u8> row, const std::string& label) {
    const model::Resource* scene = stored_scene(document());
    const auto* body = scene != nullptr ? std::get_if<model::OpaqueBody>(&scene->body) : nullptr;
    if (body == nullptr) return refusal("UI.LEVEL_SHAPE.NO_SCENE", "This level holds no stored scene, so its shapes cannot be edited.");
    Result<model::OpaqueBody> next = codecs::scene_body_with_shape_row(*body, shape_key, row);
    if (!next.ok()) return failure_of(next);
    return apply_authored(persist::author_set_resource_body(scene->id, scene->name, std::move(next.value()), *body, label), "level shape");
}

Status EditorController::clear_volumetric_light_volumes(const std::string& label) {
    return edit_stored_scene([](codecs::SceneResource& scene) { scene.volumes_56.clear(); }, label);
}

Status EditorController::clear_sound_zones(const std::string& label) {
    return edit_stored_scene(
        [](codecs::SceneResource& scene) {
            scene.sound_volumes.assign(sizeof(u32), 0);   // an empty CTableXT is its zero count
            scene.table_2720.clear();
            scene.sound_portal_groups.assign(sizeof(u32), 0);
        },
        label);
}

Status EditorController::clear_level_shapes(const std::string& label) {
    std::unordered_set<u64> owned;
    for (const model::Actor& a : document().actors) {
        if (!a.scene_node) continue;
        for (const model::SceneShape& s : a.scene_node->shapes) owned.insert(s.key);
    }
    Status failed;
    const auto carry = [&](const auto& result) {
        for (const Diagnostic& d : result.diagnostics()) failed.add(d);
    };
    const Status edited = edit_stored_scene(
        [&](codecs::SceneResource& scene) {
            Result<codecs::LogicalGraph> graph = codecs::decode_logical_graph(scene.node_graph);
            if (!graph.has_value()) return carry(graph);
            std::vector<u64> dropped;
            std::erase_if(graph.value().nodes, [&](const codecs::LogicalNode& n) {
                const bool drop = codecs::shapelists_array_of(n.type).has_value() && !owned.contains(n.key);
                if (drop) dropped.push_back(n.key);
                return drop;
            });
            if (dropped.empty()) return;
            const std::unordered_set<u64> gone(dropped.begin(), dropped.end());

            Result<std::vector<codecs::ShapeRef>> refs = codecs::shape_refs_from_scene_shape_lists(scene.shape_lists);
            if (!refs.has_value()) return carry(refs);
            codecs::ShapeSet kept;
            std::array<u32, 6> next_index{};
            for (codecs::ShapeRef& ref : refs.value()) {
                if (gone.contains(ref.key) || ref.shapelists_array >= next_index.size()) continue;
                ref.index = next_index[ref.shapelists_array]++;
                kept.shapes.push_back(std::move(ref));
            }
            Result<std::vector<u8>> lists = codecs::encode_scene_shape_lists(kept);
            if (!lists.has_value()) return carry(lists);

            std::vector<u8> block_872 = scene.block_872;
            if (!block_872.empty()) {
                Result<codecs::ShapeList> list = codecs::decode_shape_list(block_872);
                if (!list.has_value()) return carry(list);
                if (!list.value().absent) {
                    codecs::remove_shapes(list.value(), dropped);
                    Result<std::vector<u8>> encoded = codecs::encode_shape_list(list.value());
                    if (!encoded.has_value()) return carry(encoded);
                    block_872 = std::move(encoded.value());
                }
            }
            Result<codecs::SceneNodeGraph> rebuilt = codecs::rebuild_scene_graph(graph.value());
            if (!rebuilt.has_value()) return carry(rebuilt);
            scene.node_graph = std::move(rebuilt.value());
            scene.shape_lists = std::move(lists.value());
            scene.block_872 = std::move(block_872);
        },
        label);
    return failed.ok() ? edited : failed;
}

Status EditorController::edit_stored_scene(const std::function<void(codecs::SceneResource&)>& edit, const std::string& label) {
    const model::Resource* scene = stored_scene(document());
    const auto* body = scene != nullptr ? std::get_if<model::OpaqueBody>(&scene->body) : nullptr;
    if (body == nullptr) return {};
    Result<codecs::ScenePlacementModel> model = codecs::scene_model_from_body(*body);
    if (!model.ok()) return failure_of(model);
    Result<codecs::SceneResource> decoded = codecs::decode_scene_resource(model.value().remainder);
    if (!decoded.ok()) return failure_of(decoded);
    Result<std::vector<u8>> same = codecs::encode_scene_resource(decoded.value());
    if (!same.ok()) return failure_of(same);
    edit(decoded.value());
    Result<std::vector<u8>> remainder = codecs::encode_scene_resource(decoded.value());
    if (!remainder.ok()) return failure_of(remainder);
    if (remainder.value() == same.value()) return {};
    if (same.value() != model.value().remainder) {
        return refusal("UI.SCENE.REWRITE", "The level's stored scene does not re-encode to its own bytes, so it cannot be edited.");
    }
    model.value().remainder = std::move(remainder.value());
    return apply_authored(persist::author_set_resource_body(scene->id, scene->name, codecs::scene_model_to_body(model.value()), *body, label),
                          "stored scene");
}

}  // namespace echo::ui
