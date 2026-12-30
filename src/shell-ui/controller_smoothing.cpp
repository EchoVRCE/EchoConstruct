// Smoothing collision edits (F3): the stock slabs no prop owns, and collision-only shapes a mapper places.

#include <algorithm>
#include <unordered_map>
#include <unordered_set>

#include <echo/codecs/collision_model.hpp>
#include <echo/foundation/keys.hpp>
#include <ui/controller.hpp>

namespace echo::ui {
namespace {

Status smoothing_status(std::string code, std::string message) {
    Status status;
    status.add({Severity::Blocking, std::move(code), std::move(message), {}, {}});
    return status;
}

const model::Resource* opaque_resource(const model::Document& doc, std::string_view type_name) {
    const auto name = static_cast<ResourceNameHash>(static_cast<u64>(rad_hash(type_name)));
    for (const model::Resource& res : doc.resources) {
        if (res.kind == model::ResourceKind::Opaque && res.name == name) return &res;
    }
    return nullptr;
}

std::vector<codecs::SmoothingCollision> records_of(const model::Document& doc) {
    const model::Resource* res = opaque_resource(doc, codecs::bvh_emitter().type_name);
    const auto* body = res != nullptr ? std::get_if<model::OpaqueBody>(&res->body) : nullptr;
    if (body == nullptr) return {};
    Result<codecs::BvhModel> model = codecs::bvh_model_from_body(*body);
    return model.has_value() ? std::move(model.value().smoothing) : std::vector<codecs::SmoothingCollision>{};
}

}  // namespace

bool EditorController::is_collision_model(ResourceId resource) const {
    const model::Resource* res = opaque_resource(document(), codecs::bvh_emitter().type_name);
    return res != nullptr && res->id == resource;
}

const void* EditorController::collision_source() const {
    const model::Resource* physics = opaque_resource(document(), codecs::physics_emitter().type_name);
    return physics != nullptr ? static_cast<const void*>(&physics->body) : nullptr;
}

std::optional<EditorController::CollisionBodyRefs> EditorController::collision_bodies_in(const model::Document& doc) {
    const model::Resource* bvh = opaque_resource(doc, codecs::bvh_emitter().type_name);
    const model::Resource* physics = opaque_resource(doc, codecs::physics_emitter().type_name);
    const auto* bvh_body = bvh != nullptr ? std::get_if<model::OpaqueBody>(&bvh->body) : nullptr;
    const auto* physics_body = physics != nullptr ? std::get_if<model::OpaqueBody>(&physics->body) : nullptr;
    if (bvh_body == nullptr || physics_body == nullptr) return std::nullopt;
    return CollisionBodyRefs{bvh_body, physics_body};
}

std::optional<EditorController::CollisionBodies> EditorController::collision_bodies() const {
    const model::Resource* bvh = opaque_resource(document(), codecs::bvh_emitter().type_name);
    const model::Resource* physics = opaque_resource(document(), codecs::physics_emitter().type_name);
    const auto* bvh_body = bvh != nullptr ? std::get_if<model::OpaqueBody>(&bvh->body) : nullptr;
    const auto* physics_body = physics != nullptr ? std::get_if<model::OpaqueBody>(&physics->body) : nullptr;
    if (bvh_body == nullptr || physics_body == nullptr) return std::nullopt;
    return CollisionBodies{&physics->body, *bvh_body, *physics_body};
}

std::shared_ptr<const EditorController::CollisionDecode> EditorController::cached_collision_decode() const {
    return collision_decode_ != nullptr && collision_decode_source_ == collision_source() ? collision_decode_ : nullptr;
}

void EditorController::adopt_collision_decode(const void* source, std::shared_ptr<const CollisionDecode> decode) {
    if (collision_decode_source_ != collision_source()) {   // a previous level's: let it go
        collision_decode_ = nullptr;
        collision_decode_source_ = nullptr;
    }
    if (source == nullptr || source != collision_source() || decode == nullptr) return;
    collision_decode_ = std::move(decode);
    collision_decode_source_ = source;
}

const EditorController::CollisionDecode& EditorController::current_collision_decode() {
    const void* source = collision_source();
    if (collision_decode_ == nullptr || source != collision_decode_source_) {
        auto decode = std::make_shared<CollisionDecode>();
        if (source != nullptr) {
            decode->slabs = codecs::level_slabs(document());
            decode->solver = codecs::level_solver_triangles(document());
        }
        collision_decode_ = std::move(decode);
        collision_decode_source_ = source;
    }
    return *collision_decode_;
}

const std::vector<codecs::CollisionSlab>& EditorController::collision_slabs() { return current_collision_decode().slabs; }

const std::vector<codecs::SolverTriangle>& EditorController::collision_solver_triangles() {
    return current_collision_decode().solver;
}

std::vector<codecs::SmoothingCollision> EditorController::smoothing_collision() const {
    std::vector<codecs::SmoothingCollision> records = records_of(document());
    // Without a decode yet no slab is known, so no record can be on a piece that is not listed.
    if (const std::shared_ptr<const CollisionDecode> decode = cached_collision_decode()) codecs::adopt_unique_slab_keys(records, decode->slabs);
    return records;
}

std::optional<codecs::SmoothingCollision> EditorController::smoothing_record(u64 key) {
    return std::move(smoothing_records(std::span<const u64>(&key, 1)).front());
}

std::vector<std::optional<codecs::SmoothingCollision>> EditorController::smoothing_records(std::span<const u64> keys) {
    const std::vector<codecs::CollisionSlab>& slabs = collision_slabs();
    std::vector<codecs::SmoothingCollision> records = smoothing_collision();
    std::unordered_map<u64, std::size_t> record_at;
    record_at.reserve(records.size());
    for (std::size_t i = 0; i < records.size(); ++i) record_at.emplace(records[i].key, i);
    std::vector<std::optional<codecs::SmoothingCollision>> out;
    out.reserve(keys.size());
    for (const u64 key : keys) {
        if (const auto at = record_at.find(key); at != record_at.end()) {
            out.emplace_back(records[at->second]);
            continue;
        }
        const auto it = std::lower_bound(slabs.begin(), slabs.end(), key,
                                         [](const codecs::CollisionSlab& s, u64 k) { return s.key < k; });
        out.push_back(it != slabs.end() && it->key == key ? std::optional(codecs::slab_edit(*it)) : std::nullopt);
    }
    return out;
}

namespace {

template <class Change>
Status change_record(EditorController& c, u64 key, const std::string& label, Change change) {
    std::optional<codecs::SmoothingCollision> record = c.smoothing_record(key);
    if (!record) return smoothing_status("UI.SMOOTHING.UNKNOWN", "That smoothing collision is no longer in the level.");
    std::vector<codecs::SmoothingCollision> records = c.smoothing_collision();
    std::erase_if(records, [&](const codecs::SmoothingCollision& s) { return s.key == key; });
    if (change(*record)) records.push_back(std::move(*record));
    return c.set_smoothing_records(std::move(records), label);
}

}  // namespace

Status EditorController::set_smoothing_records(std::vector<codecs::SmoothingCollision> records, const std::string& label) {
    const model::Resource* res = opaque_resource(document(), codecs::bvh_emitter().type_name);
    std::optional<model::BodyPatch> patch = codecs::smoothing_collision_patch(document(), std::move(records));
    if (res == nullptr || !patch) return smoothing_status("UI.COLLISION.NO_MODEL", "This level has no collision model to change.");
    const Status status = apply_authored(
        persist::author_set_resource_body(res->id, res->name, std::move(patch->after), std::move(patch->before), label), "smoothing collision");
    // Every caller commits once per gesture; without the seal a second drag of the shape joins the first's undo step.
    session_.seal_history();
    return status;
}

Status EditorController::set_smoothing_box(u64 key, const Obb& box) {
    return change_record(*this, key, "Move smoothing collision", [&](codecs::SmoothingCollision& s) {
        s.box = box;
        if (s.kind == codecs::SmoothingKind::Panel) s.box.half.z = codecs::kPanelHalfThickness;
        return true;
    });
}

Status EditorController::set_smoothing_filter(u64 key, const codecs::BodyFilter& filter) {
    return change_record(*this, key, "Smoothing collision flags", [&](codecs::SmoothingCollision& s) {
        s.filter = filter;
        return true;
    });
}

Status EditorController::delete_smoothing(u64 key) {
    return change_record(*this, key, "Delete smoothing collision", [](codecs::SmoothingCollision& s) {
        s.deleted = true;
        return s.kind == codecs::SmoothingKind::Slab;
    });
}

Status EditorController::delete_smoothing(std::span<const u64> keys) {
    std::vector<std::optional<codecs::SmoothingCollision>> found = smoothing_records(keys);
    if (std::ranges::any_of(found, [](const auto& r) { return !r.has_value(); })) {
        return smoothing_status("UI.SMOOTHING.UNKNOWN", "That smoothing collision is no longer in the level.");
    }
    const std::unordered_set<u64> deleting(keys.begin(), keys.end());
    std::vector<codecs::SmoothingCollision> records = smoothing_collision();
    std::erase_if(records, [&](const codecs::SmoothingCollision& s) { return deleting.contains(s.key); });
    std::unordered_set<u64> written;
    for (std::optional<codecs::SmoothingCollision>& record : found) {
        if (record->kind != codecs::SmoothingKind::Slab || !written.insert(record->key).second) continue;
        record->deleted = true;
        records.push_back(std::move(*record));
    }
    const std::string label = keys.size() == 1 ? "Delete smoothing collision" : "Delete " + std::to_string(keys.size()) + " collision pieces";
    return set_smoothing_records(std::move(records), label);
}

Result<u64> EditorController::add_smoothing_shape(codecs::SmoothingKind kind, const Obb& box, const codecs::BodyFilter& filter) {
    if (kind == codecs::SmoothingKind::Slab) {
        return Result<u64>({{Severity::Blocking, "UI.SMOOTHING.KIND", "Only boxes and panels can be placed.", {}, {}}});
    }
    std::vector<codecs::SmoothingCollision> records = smoothing_collision();
    u64 key = static_cast<u64>(rad_hash("smoothing/placed")) ^ (records.size() + 1);
    const auto taken = [&](u64 k) {
        return std::any_of(records.begin(), records.end(), [&](const codecs::SmoothingCollision& s) { return s.key == k; });
    };
    while (taken(key)) ++key;
    records.push_back(codecs::smoothing_shape(kind, box, filter, key));
    const Status status = set_smoothing_records(std::move(records),
                                                kind == codecs::SmoothingKind::Box ? "Add smoothing box" : "Add smoothing panel");
    if (!status.ok()) return Result<u64>(std::vector<Diagnostic>(status.diagnostics().begin(), status.diagnostics().end()));
    return key;
}

}  // namespace echo::ui
