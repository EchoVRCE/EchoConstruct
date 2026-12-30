#include <echo/codecs/placement_model.hpp>
#include <echo/codecs/scene_resource.hpp>
#include <echo/codecs/volumetric_lights.hpp>
#include <echo/foundation/keys.hpp>
#include <ui/controller.hpp>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <numeric>
#include <string>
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

Result<u32> refused_row(const Status& status) {
    return Result<u32>(std::vector<Diagnostic>(status.diagnostics().begin(), status.diagnostics().end()));
}

Status bad_row() { return refusal("UI.VOLUME.ROW", "That soft light block is no longer in the level."); }

bool finite(const codecs::VolumetricLight& v) {
    const f32 values[] = {v.position.x, v.position.y, v.position.z, v.colour.x, v.colour.y, v.colour.z, v.intensity,
                          v.forward.x, v.forward.y, v.forward.z, v.right.x, v.right.y, v.right.z, v.left.x, v.left.y,
                          v.left.z, v.far_offset, v.near_offset, v.radius_offset, v.left_slope, v.right_slope,
                          v.slices, v.atten_factor, v.offset_start, v.proximity_end, v.proximity_start,
                          v.proximity_intensity, v.distant_start, v.distant_end, v.distant_intensity};
    for (const Vec3& p : v.verts)
        if (!std::isfinite(p.x) || !std::isfinite(p.y) || !std::isfinite(p.z)) return false;
    return std::all_of(std::begin(values), std::end(values), [](f32 f) { return std::isfinite(f); });
}

bool same_shape(const codecs::VolumetricLight& a, const codecs::VolumetricLight& b) {
    return std::memcmp(&a.position, &b.position, sizeof(Vec3)) == 0
           && std::memcmp(a.verts.data(), b.verts.data(), sizeof(a.verts)) == 0;
}

u64 fresh_volume_name(std::span<const codecs::VolumetricLight> rows) {
    std::unordered_set<u64> taken;
    for (const codecs::VolumetricLight& v : rows) taken.insert(v.name);
    for (std::size_t n = rows.size();; ++n) {
        const auto name = static_cast<u64>(rad_hash("volumetric_light_" + std::to_string(n)));
        if (name != 0 && !taken.contains(name)) return name;
    }
}

}  // namespace

std::span<const codecs::VolumetricLight> EditorController::volumetric_lights() const {
    if (volume_cache_.generation == generation_ && volume_cache_.revision == scene_revision_) return volume_cache_.rows;
    volume_cache_ = {generation_, scene_revision_, {}};
    const model::Resource* scene = session_.is_open() ? stored_scene(document()) : nullptr;
    const auto* body = scene != nullptr ? std::get_if<model::OpaqueBody>(&scene->body) : nullptr;
    if (body == nullptr) return volume_cache_.rows;
    Result<codecs::ScenePlacementModel> model = codecs::scene_model_from_body(*body);
    if (!model.ok()) return volume_cache_.rows;
    Result<codecs::SceneResource> decoded = codecs::decode_scene_resource(model.value().remainder);
    if (decoded.ok()) volume_cache_.rows = codecs::volumetric_lights_of(decoded.value().volumes_56);
    return volume_cache_.rows;
}

Status EditorController::edit_volume_table(
    const std::function<void(std::vector<codecs::SceneRecord<296>>&, std::vector<u32>&)>& edit, const std::string& label) {
    const model::Resource* scene = stored_scene(document());
    const auto* body = scene != nullptr ? std::get_if<model::OpaqueBody>(&scene->body) : nullptr;
    if (body == nullptr) return refusal("UI.VOLUME.NO_SCENE", "This level has no soft light blocks to edit.");
    Result<codecs::ScenePlacementModel> model = codecs::scene_model_from_body(*body);
    if (!model.ok()) return failure_of(model);
    Result<codecs::SceneResource> decoded = codecs::decode_scene_resource(model.value().remainder);
    if (!decoded.ok()) return failure_of(decoded);
    Result<std::vector<u8>> same = codecs::encode_scene_resource(decoded.value());
    if (!same.ok()) return failure_of(same);
    if (same.value() != model.value().remainder) {
        return refusal("UI.SCENE.REWRITE", "The level's stored scene does not re-encode to its own bytes, so it cannot be edited.");
    }
    std::vector<u32> source = model.value().volume_source.value_or(std::vector<u32>{});
    if (!model.value().volume_source) {
        source.resize(decoded.value().volumes_56.size());
        std::iota(source.begin(), source.end(), 0u);
    }
    const std::vector<u32> source_before = source;
    edit(decoded.value().volumes_56, source);
    Result<std::vector<u8>> remainder = codecs::encode_scene_resource(decoded.value());
    if (!remainder.ok()) return failure_of(remainder);
    if (remainder.value() == same.value() && source == source_before) return {};
    model.value().remainder = std::move(remainder.value());
    model.value().volume_source = std::move(source);
    return apply_authored(persist::author_set_resource_body(scene->id, scene->name, codecs::scene_model_to_body(model.value()), *body, label),
                          "volumetric light");
}

Status EditorController::set_volumetric_light(u32 row, const codecs::VolumetricLight& light, const std::string& label) {
    if (row >= volumetric_lights().size()) return bad_row();
    if (!finite(light)) return refusal("UI.VOLUME.VALUE", "A soft light block needs real numbers in every field.");
    return edit_volume_table(
        [&](std::vector<codecs::SceneRecord<296>>& rows, std::vector<u32>& source) {
            if (!same_shape(codecs::volumetric_light_of(rows[row]), light)) source[row] = codecs::kNoVolumeSource;
            rows[row] = codecs::volumetric_row_of(light);
        },
        label);
}

Result<u32> EditorController::add_volumetric_light(Vec3 centre) {
    if (!std::isfinite(centre.x) || !std::isfinite(centre.y) || !std::isfinite(centre.z)) {
        return refused_row(refusal("UI.VOLUME.VALUE", "A soft light block needs a real position."));
    }
    const std::span<const codecs::VolumetricLight> rows = volumetric_lights();
    const auto row = static_cast<u32>(rows.size());
    const codecs::VolumetricLight light = codecs::default_volumetric_light(centre, fresh_volume_name(rows));
    const Status status = edit_volume_table(
        [&](std::vector<codecs::SceneRecord<296>>& table, std::vector<u32>& source) {
            table.push_back(codecs::volumetric_row_of(light));
            source.push_back(codecs::kNoVolumeSource);
        },
        "Add soft light block");
    if (!status.ok()) return refused_row(status);
    select_scene_object(SceneObjectRef{SceneObjectRef::Type::VolumetricLight, row, light.name});
    return row;
}

Result<u32> EditorController::duplicate_volumetric_light(u32 row) {
    const std::span<const codecs::VolumetricLight> rows = volumetric_lights();
    if (row >= rows.size()) return refused_row(bad_row());
    codecs::VolumetricLight copy = rows[row];
    copy.name = fresh_volume_name(rows);
    const Trs  from = codecs::volume_frame(copy);
    Trs        to = from;
    const Aabb box = codecs::volume_bounds(copy);
    to.pos.x += std::max(1.f, box.hi.x - box.lo.x);   // beside the original, not inside it
    copy = codecs::volume_moved(copy, from, to);
    const auto added = static_cast<u32>(rows.size());
    const Status status = edit_volume_table(
        [&](std::vector<codecs::SceneRecord<296>>& table, std::vector<u32>& source) {
            table.push_back(codecs::volumetric_row_of(copy));
            source.push_back(codecs::kNoVolumeSource);
        },
        "Duplicate soft light block");
    if (!status.ok()) return refused_row(status);
    select_scene_object(SceneObjectRef{SceneObjectRef::Type::VolumetricLight, added, copy.name});
    return added;
}

Status EditorController::delete_volumetric_light(u32 row) {
    if (row >= volumetric_lights().size()) return bad_row();
    select_scene_object(std::nullopt);
    return edit_volume_table(
        [&](std::vector<codecs::SceneRecord<296>>& rows, std::vector<u32>& source) {
            rows.erase(rows.begin() + row);
            source.erase(source.begin() + row);
        },
        "Delete soft light block");
}

}  // namespace echo::ui
