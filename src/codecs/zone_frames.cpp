#include <echo/codecs/zone_frames.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <string_view>

#include <echo/codecs/emitters.hpp>
#include <echo/codecs/placement_model.hpp>
#include <echo/document-model/minted_name.hpp>
#include <echo/document-model/nested_edit.hpp>
#include <echo/spec-registry/registry.hpp>

namespace echo::codecs {
namespace {

using Fields = std::vector<std::pair<FieldId, model::FieldValue>>;

constexpr u32 kHangsOnObject = 0x200;

const std::vector<CsNameHash>& zone_systems() {
    static const std::vector<CsNameHash> systems{system_of_type("CEventCRWin10"), system_of_type("CR15KillVolCRWin10"),
                                                 system_of_type("CCheckpointCRWin10")};
    return systems;
}

Vec3 add(Vec3 a, Vec3 b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
Vec3 mul(Vec3 a, Vec3 b) { return {a.x * b.x, a.y * b.y, a.z * b.z}; }
f32  dot(Vec3 a, Vec3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
Quat conjugate(Quat q) { return {-q.x, -q.y, -q.z, q.w}; }
Quat multiply(Quat a, Quat b) {
    return {a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y, a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
            a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w, a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z};
}
Vec3 rotate(Quat q, Vec3 v) {
    const Quat r = multiply(multiply(q, Quat{v.x, v.y, v.z, 0.f}), conjugate(q));
    return {r.x, r.y, r.z};
}
f32 ratio(f32 to, f32 from) { return std::fabs(from) < 1e-6f ? 1.f : to / from; }
Vec3 growth(const Trs& ref, const Trs& now) {
    return {ratio(now.scale.x, ref.scale.x), ratio(now.scale.y, ref.scale.y), ratio(now.scale.z, ref.scale.z)};
}

// An imported object's transform can differ from its scene pose by float noise; that is no move.
bool near_pose(const Trs& a, const Trs& b) {
    const auto near = [](f32 x, f32 y, f32 eps) { return std::fabs(x - y) <= eps; };
    return near(a.pos.x, b.pos.x, 1e-4f) && near(a.pos.y, b.pos.y, 1e-4f) && near(a.pos.z, b.pos.z, 1e-4f)
        && near(a.rot.x, b.rot.x, 1e-6f) && near(a.rot.y, b.rot.y, 1e-6f) && near(a.rot.z, b.rot.z, 1e-6f)
        && near(a.rot.w, b.rot.w, 1e-6f) && near(a.scale.x, b.scale.x, 1e-6f) && near(a.scale.y, b.scale.y, 1e-6f)
        && near(a.scale.z, b.scale.z, 1e-6f);
}

constexpr std::size_t kUnsureSize = sizeof(Trs) + 1;   // the reference, then one byte for the open question

const std::vector<u8>* reference_bytes(const model::ComponentInstance& zone) {
    const auto held = std::ranges::find(zone.fields, registry::kFieldZoneReference, &std::pair<FieldId, model::FieldValue>::first);
    const auto* bytes = held != zone.fields.end() ? std::get_if<std::vector<u8>>(&held->second.v) : nullptr;
    return bytes != nullptr && (bytes->size() == sizeof(Trs) || bytes->size() == kUnsureSize) ? bytes : nullptr;
}

bool is_unmarked_zone(const model::ComponentInstance& c) {
    return is_zone_system(c.system) && !zone_hangs_on_object(c) && !stored_zone_reference(c);
}

std::optional<u64> copied_from(const model::Actor& actor) {
    for (const model::ComponentInstance& c : actor.components)
        for (const auto& [id, value] : c.fields)
            if (const u64* source = id == copied_from_field() ? std::get_if<u64>(&value.v) : nullptr) return *source;
    return std::nullopt;
}

bool default_centres(const model::ComponentInstance& zone) {
    for (const char* kind : {"boxes", "spheres"}) {
        const Result<model::NestedTable> shapes = model::read_nested(zone, kind);
        if (!shapes.has_value()) continue;
        for (const model::NestedRow& row : shapes.value().rows)
            for (const auto& [name, value] : row.leaves)
                if (const Vec3* v = name == "Position" ? std::get_if<Vec3>(&value.v) : nullptr; v != nullptr && dot(*v, *v) != 0.f) return false;
    }
    return true;
}

bool has_shapes(const model::ComponentInstance& zone) {
    return std::ranges::any_of(std::array{"boxes", "spheres"}, [&](const char* kind) {
        const Result<model::NestedTable> shapes = model::read_nested(zone, kind);
        return shapes.has_value() && !shapes.value().rows.empty();
    });
}

bool same_shapes(const model::ComponentInstance& a, const model::ComponentInstance& b) {
    for (const char* kind : {"boxes", "spheres"}) {
        const Result<model::NestedTable> x = model::read_nested(a, kind), y = model::read_nested(b, kind);
        if (!x.has_value() || !y.has_value() || x.value().rows.size() != y.value().rows.size()) return false;
        for (std::size_t r = 0; r < x.value().rows.size(); ++r) {
            const bool same = std::ranges::equal(x.value().rows[r].leaves, y.value().rows[r].leaves, [](const auto& l, const auto& m) {
                if (const Vec3* v = std::get_if<Vec3>(&l.second.v)) {
                    const Vec3* w = std::get_if<Vec3>(&m.second.v);
                    return w != nullptr && std::memcmp(v, w, sizeof *v) == 0;
                }
                if (const Quat* q = std::get_if<Quat>(&l.second.v)) {
                    const Quat* w = std::get_if<Quat>(&m.second.v);
                    return w != nullptr && std::memcmp(q, w, sizeof *q) == 0;
                }
                const f32 *s = std::get_if<f32>(&l.second.v), *t = std::get_if<f32>(&m.second.v);
                return s != nullptr && t != nullptr && *s == *t;
            });
            if (!same) return false;
        }
    }
    return true;
}

}  // namespace

bool is_zone_system(CsNameHash system) noexcept { return std::ranges::find(zone_systems(), system) != zone_systems().end(); }

bool zone_hangs_on_object(const model::ComponentInstance& zone) {
    const std::optional<FieldId> id = record_field_id(zone.system, "component_flags");
    const auto held = id ? std::ranges::find(zone.fields, *id, &std::pair<FieldId, model::FieldValue>::first) : zone.fields.end();
    const u32* flags = held != zone.fields.end() ? std::get_if<u32>(&held->second.v) : nullptr;
    return flags != nullptr && (*flags & kHangsOnObject) != 0;
}

std::optional<Trs> stored_zone_reference(const model::ComponentInstance& zone) {
    const std::vector<u8>* bytes = reference_bytes(zone);
    if (bytes == nullptr) return std::nullopt;
    Trs ref;
    std::memcpy(&ref, bytes->data(), sizeof ref);
    return ref;
}

bool zone_is_unsure(const model::ComponentInstance& zone) {
    const std::vector<u8>* bytes = reference_bytes(zone);
    return bytes != nullptr && bytes->size() == kUnsureSize;
}

model::FieldValue zone_reference_value(const Trs& ref) {
    std::vector<u8> bytes(sizeof ref);
    std::memcpy(bytes.data(), &ref, sizeof ref);
    return {registry::ValueKind::Bytes, std::move(bytes)};
}

void drop_zone_reference(Fields& fields) {
    std::erase_if(fields, [](const auto& f) { return f.first == registry::kFieldZoneReference; });
}

void store_zone_reference(model::ComponentInstance& zone, const Trs& ref) {
    drop_zone_reference(zone.fields);
    const auto at = std::ranges::upper_bound(zone.fields, registry::kFieldZoneReference, {}, &std::pair<FieldId, model::FieldValue>::first);
    zone.fields.emplace(at, registry::kFieldZoneReference, zone_reference_value(ref));
}

void store_copied_zone_references(std::span<model::ComponentInstance> rows) {
    if (std::ranges::none_of(rows, is_unmarked_zone)) return;
    model::Actor source;
    source.components.assign(rows.begin(), rows.end());
    const Trs ref = bounds_reference_pose({}, source);
    for (model::ComponentInstance& row : rows)
        if (is_unmarked_zone(row)) store_zone_reference(row, ref);
}

Trs zone_reference(const Trs* import_pose, const model::Actor& actor, const model::ComponentInstance& zone) {
    if (const std::optional<Trs> stored = stored_zone_reference(zone)) return *stored;
    return import_pose != nullptr ? *import_pose : actor.transform;
}

Trs zone_view_reference(const Trs* import_pose, const model::Actor& actor, const model::ComponentInstance& zone) {
    return zone_hangs_on_object(zone) ? Trs{} : zone_reference(import_pose, actor, zone);
}

Trs zone_drag_frame(const Trs& ref, const Trs& now) { return {now.rot, now.pos, growth(ref, now)}; }

Obb zone_box_on_object(const Trs& ref, const Obb& stored) {
    const Quat back = conjugate(ref.rot);
    const Vec3 local = rotate(back, {stored.pos.x - ref.pos.x, stored.pos.y - ref.pos.y, stored.pos.z - ref.pos.z});
    return {local, multiply(back, stored.rot), stored.half};
}

Obb zone_box_from_object(const Trs& ref, const Obb& on_object) {
    return {add(rotate(ref.rot, on_object.pos), ref.pos), multiply(ref.rot, on_object.rot), on_object.half};
}

Obb zone_box_world(const Trs& ref, const Trs& now, const Obb& stored, bool* exact) {
    if (exact != nullptr) *exact = true;
    if (near_pose(ref, now)) return stored;
    const Vec3 grow = growth(ref, now);
    const Obb  on_object = zone_box_on_object(ref, stored);
    const Vec3 half = on_object.half;
    const Vec3 axes[]{rotate(on_object.rot, {1.f, 0.f, 0.f}), rotate(on_object.rot, {0.f, 1.f, 0.f}), rotate(on_object.rot, {0.f, 0.f, 1.f})};
    const Vec3 edges[]{mul(mul(axes[0], {half.x, half.x, half.x}), grow), mul(mul(axes[1], {half.y, half.y, half.y}), grow),
                       mul(mul(axes[2], {half.z, half.z, half.z}), grow)};
    f32 around[3]{};
    for (int axis = 0; axis < 3; ++axis) {
        for (int edge = 0; edge < 3; ++edge) {
            const f32 reach = std::fabs(dot(axes[axis], edges[edge]));
            around[axis] += reach;
            if (exact != nullptr && edge != axis && reach > 1e-3f) *exact = false;
        }
    }
    return {add(rotate(now.rot, mul(on_object.pos, grow)), now.pos), multiply(now.rot, on_object.rot), {around[0], around[1], around[2]}};
}

f32 zone_radius_world(const Trs& ref, const Trs& now, f32 stored) {
    return near_pose(ref, now) ? stored : stored * largest_scale_ratio(ref, now);
}

void carry_zone_shapes(CsNameHash system, const Trs& ref, const Trs& now, Fields& fields) {
    if (near_pose(ref, now)) return;
    model::ComponentInstance zone;
    zone.system = system;
    zone.fields = fields;
    for (const char* kind : {"boxes", "spheres"}) {
        const Result<model::NestedTable> stored = model::read_nested(zone, kind);
        if (!stored.has_value() || stored.value().rows.empty()) continue;
        model::NestedTable carried = stored.value();
        for (model::NestedRow& row : carried.rows) {
            Vec3 *centre = nullptr, *half = nullptr;
            Quat* turn = nullptr;
            f32*  radius = nullptr;
            for (auto& [name, value] : row.leaves) {
                if (name == "Position") centre = std::get_if<Vec3>(&value.v);
                else if (name == "HalfSize") half = std::get_if<Vec3>(&value.v);
                else if (name == "Orientation") turn = std::get_if<Quat>(&value.v);
                else if (name == "Radius") radius = std::get_if<f32>(&value.v);
            }
            if (centre != nullptr && half != nullptr && turn != nullptr) {
                const Obb world = zone_box_world(ref, now, {*centre, *turn, *half});
                *centre = world.pos;
                *turn = world.rot;
                *half = world.half;
            } else if (centre != nullptr && radius != nullptr) {
                *centre = carry_point(ref, now, *centre);
                *radius = zone_radius_world(ref, now, *radius);
            }
        }
        Result<model::ComponentInstance> written = model::write_nested(zone, carried);
        if (written.has_value()) zone = std::move(written.value());
    }
    fields = std::move(zone.fields);
}

std::vector<UnmarkedZone> unmarked_zones(const model::Document& doc, const std::unordered_map<u64, Trs>& import_poses) {
    std::vector<UnmarkedZone> out;
    std::unordered_map<u64, const model::Actor*> by_nodeid;
    const auto kit_part = [&](const model::Actor& actor) {
        // A kit's minted parts say so in their name; the parts it keeps have their stock name, which no copy has.
        return !doc.level.kits.empty() && !copied_from(actor)
            && (persistence::is_minted_name(actor.name) || actor.name.find('/') == std::string::npos);
    };
    // The stock object a copy's untouched shapes were laid out for; a copy names the first object of its chain.
    const auto stock_source = [&](const model::Actor& actor, const model::ComponentInstance& zone) -> const Trs* {
        const std::optional<u64> source = copied_from(actor);
        const auto pose = source ? import_poses.find(*source) : import_poses.end();
        const auto live = source ? by_nodeid.find(*source) : by_nodeid.end();
        if (pose == import_poses.end() || live == by_nodeid.end()) return nullptr;
        const auto original = std::ranges::find(live->second->components, zone.system, &model::ComponentInstance::system);
        return original != live->second->components.end() && same_shapes(*original, zone) ? &pose->second : nullptr;
    };
    for (const model::Actor& actor : doc.actors) {
        const auto imported = import_poses.find(static_cast<u64>(actor.nodeid));
        for (const model::ComponentInstance& zone : actor.components) {
            if (!is_unmarked_zone(zone)) continue;
            if (imported != import_poses.end()) {
                // The game's own zones at 0,0,0 all sit on objects at 0,0,0: here the maker added the component.
                if (has_shapes(zone) && default_centres(zone) && !near_pose(imported->second, Trs{}))
                    out.push_back({actor.id, actor.nodeid, zone.system, zone.instance_name, Trs{}, false});
                continue;
            }
            if (by_nodeid.empty())
                for (const model::Actor& a : doc.actors) by_nodeid.emplace(static_cast<u64>(a.nodeid), &a);
            UnmarkedZone found{actor.id, actor.nodeid, zone.system, zone.instance_name, actor.transform, false};
            if (const Trs* stock = stock_source(actor, zone)) found.reference = *stock;
            else if (kit_part(actor)) found.reference = actor.transform;
            else if (default_centres(zone) || near_pose(actor.transform, Trs{})) found.reference = Trs{};
            else found.unsure = true;
            out.push_back(found);
        }
    }
    return out;
}

std::vector<MarkedZone> older_zones_marked(const model::Document& doc) {
    std::vector<MarkedZone> out;
    const auto scene = static_cast<ResourceNameHash>(static_cast<u64>(rad_hash(scene_emitter().type_name)));
    std::optional<std::unordered_map<u64, Trs>> import_poses = import_pose_map(doc);
    // Without the poses of a level that has a scene, its own objects' zones would count as the maker's.
    if (!import_poses && std::ranges::find(doc.resources, scene, &model::Resource::name) != doc.resources.end()) return out;
    if (!import_poses) import_poses.emplace();

    std::unordered_map<u32, const model::Actor*> actors;
    for (const model::Actor& actor : doc.actors) actors.emplace(static_cast<u32>(actor.id), &actor);
    for (const UnmarkedZone& found : unmarked_zones(doc, *import_poses)) {
        const model::Actor& actor = *actors.at(static_cast<u32>(found.actor));
        const auto imported = import_poses->find(static_cast<u64>(actor.nodeid));
        const Trs& placed_at = imported != import_poses->end() ? imported->second : actor.transform;
        for (const model::ComponentInstance& zone : actor.components) {
            if (zone.system != found.system || zone.instance_name != found.instance || !is_unmarked_zone(zone)) continue;
            MarkedZone& marked = out.emplace_back(found.actor, zone, !near_pose(found.reference, placed_at), found.unsure);
            store_zone_reference(marked.zone, found.reference);
            if (!found.unsure) continue;
            const auto stored = std::ranges::find(marked.zone.fields, registry::kFieldZoneReference, &std::pair<FieldId, model::FieldValue>::first);
            std::get<std::vector<u8>>(stored->second.v).push_back(1);
        }
    }
    return out;
}

}  // namespace echo::codecs
