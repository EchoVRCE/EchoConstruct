#include <ui/goal_zones.hpp>

#include <algorithm>
#include <cstring>
#include <optional>
#include <utility>
#include <vector>

#include <echo/codecs/emitters.hpp>
#include <echo/codecs/placement_model.hpp>
#include <echo/spec-registry/registry.hpp>
#include <ui/controller.hpp>
#include <ui/handle_math.hpp>

namespace echo::ui {
namespace {

using Fields = std::vector<std::pair<FieldId, model::FieldValue>>;

GoalZoneMutant g_mutant = GoalZoneMutant::None;

std::optional<FieldId> field_of(std::string_view name) {
    if (name.empty()) return std::nullopt;
    return codecs::record_field_id(goal_zone_system(), name);
}

struct ZoneFields {
    std::optional<FieldId> centre, rotation, size;
};

const ZoneFields& zone_fields(const GoalZoneSpec& spec) {
    static const auto all = [] {
        std::vector<ZoneFields> out;
        for (const GoalZoneSpec& z : kGoalZones) out.push_back({field_of(z.centre), field_of(z.rotation), field_of(z.size)});
        return out;
    }();
    return all[static_cast<std::size_t>(&spec - kGoalZones)];
}

const model::FieldValue* stored_value(const model::ComponentInstance& comp, std::optional<FieldId> id) {
    if (!id) return nullptr;
    for (const auto& [field, value] : comp.fields) {
        if (field == *id) return &value;
    }
    return nullptr;
}

template <class T>
const T* stored_as(const model::ComponentInstance& comp, std::optional<FieldId> id) {
    const model::FieldValue* v = stored_value(comp, id);
    return v ? std::get_if<T>(&v->v) : nullptr;
}

template <class T>
T* value_in(Fields& fields, std::optional<FieldId> id) {
    if (!id) return nullptr;
    for (auto& [field, value] : fields) {
        if (field == *id) return std::get_if<T>(&value.v);
    }
    return nullptr;
}

template <class T>
bool same_bits(const T& a, const T& b) { return std::memcmp(&a, &b, sizeof(T)) == 0; }

bool zone_used(GoalZoneShape shape, const Vec3& half) {
    return shape == GoalZoneShape::Box ? half.x != 0.f || half.y != 0.f || half.z != 0.f : half.x != 0.f;
}

Fields& as_fields(const GoalZoneSpec& spec, const GoalZone& zone) {
    thread_local Fields fields;   // reused: the handles derive every volume every frame
    fields.clear();
    const ZoneFields& ids = zone_fields(spec);
    if (ids.centre) fields.push_back({*ids.centre, {registry::ValueKind::Vec3, zone.centre}});
    if (ids.rotation) fields.push_back({*ids.rotation, {registry::ValueKind::Quat, zone.rotation}});
    if (ids.size) {
        if (spec.shape == GoalZoneShape::Box) fields.push_back({*ids.size, {registry::ValueKind::Vec3, zone.half}});
        else fields.push_back({*ids.size, {registry::ValueKind::F32, zone.half.x}});
    }
    return fields;
}

// Whether the export moves this goal's volumes at all: the placement stage decides (an unmoved goal, or one off
// by float noise, keeps its record), so it is asked with a probe box rather than re-deciding here.
bool export_carries(const PlacementPoses& poses, const model::Actor& actor) {
    const GoalZoneSpec& goal_box = kGoalZones[1];
    const GoalZone      probe{.centre = {actor.transform.pos.x + 1.f, actor.transform.pos.y + 2.f, actor.transform.pos.z + 3.f},
                              .rotation = {},
                              .half = {1.f, 1.f, 1.f},
                              .used = true};
    Fields& fields = as_fields(goal_box, probe);
    if (fields.size() != 3) return false;
    poses.derive_record(goal_zone_system(), actor, fields);
    const Vec3* centre = value_in<Vec3>(fields, zone_fields(goal_box).centre);
    const Quat* rotation = value_in<Quat>(fields, zone_fields(goal_box).rotation);
    const Vec3* half = value_in<Vec3>(fields, zone_fields(goal_box).size);
    return centre && rotation && half &&
           !(same_bits(*centre, probe.centre) && same_bits(*rotation, probe.rotation) && same_bits(*half, probe.half));
}

Quat conjugate(const Quat& q) { return {-q.x, -q.y, -q.z, q.w}; }

}  // namespace

const GoalZoneSpec* find_goal_zone(std::string_view name) noexcept {
    const auto it = std::ranges::find(kGoalZones, name, &GoalZoneSpec::name);
    return it != std::end(kGoalZones) ? &*it : nullptr;
}

CsNameHash goal_zone_system() noexcept {
    static const CsNameHash system = [] {
        for (const codecs::CrEmitter& e : codecs::cr_emitters()) {
            if (e.type_name == registry::kFlagBaseType) return e.system;
        }
        return CsNameHash{};
    }();
    return system;
}

std::optional<GoalZone> read_goal_zone(const model::ComponentInstance& comp, const GoalZoneSpec& spec) {
    const ZoneFields& ids = zone_fields(spec);
    const Vec3*       centre = stored_as<Vec3>(comp, ids.centre);
    if (centre == nullptr) return std::nullopt;
    GoalZone zone{.centre = *centre};
    if (spec.shape == GoalZoneShape::Box) {
        const Quat* rotation = stored_as<Quat>(comp, ids.rotation);
        const Vec3* half = stored_as<Vec3>(comp, ids.size);
        if (rotation == nullptr || half == nullptr) return std::nullopt;
        zone.rotation = *rotation;
        zone.half = *half;
    } else {
        const f32* radius = stored_as<f32>(comp, ids.size);
        if (radius == nullptr) return std::nullopt;
        zone.half = {*radius, *radius, *radius};
    }
    zone.used = zone_used(spec.shape, zone.half);
    return zone;
}

const PlacementPoses& goal_zone_poses(const EditorController& controller) {
    struct Cache {
        const model::Document*        doc{};
        u64                           generation{};
        std::size_t                   resets{};
        std::optional<PlacementPoses> poses;
    };
    static Cache cache;
    const model::Document& doc = controller.document();
    const u64              generation = controller.document_generation();
    const std::size_t      resets = controller.counters().resets;
    if (!cache.poses || cache.doc != &doc || cache.generation != generation || cache.resets != resets) {
        cache.poses.emplace(doc);
        cache.doc = &doc;
        cache.generation = generation;
        cache.resets = resets;
    }
    return *cache.poses;
}

GoalZone goal_zone_world(const PlacementPoses& poses, const model::Actor& actor, const GoalZoneSpec& spec, const GoalZone& stored) {
    if (!stored.used) {
        // Stacked above the goal along its own up axis, one step per volume, so no two unused handles (nor the
        // goal's own marker) share a grab point.
        const f32  step = 3.f * kGoalZoneMinShown * static_cast<f32>(1 + (&spec - kGoalZones));
        const Vec3 up = inspect::rotate(actor.transform.rot, {0.f, step, 0.f});
        return {.centre = {actor.transform.pos.x + up.x, actor.transform.pos.y + up.y, actor.transform.pos.z + up.z},
                .rotation = actor.transform.rot,
                .half = {kGoalZoneMinShown, kGoalZoneMinShown, kGoalZoneMinShown},
                .used = false};
    }
    Fields& fields = as_fields(spec, stored);
    poses.derive_record(goal_zone_system(), actor, fields);
    const ZoneFields& ids = zone_fields(spec);
    GoalZone          world = stored;
    if (const Vec3* c = value_in<Vec3>(fields, ids.centre)) world.centre = *c;
    if (const Quat* r = value_in<Quat>(fields, ids.rotation)) world.rotation = *r;
    if (spec.shape == GoalZoneShape::Box) {
        if (const Vec3* h = value_in<Vec3>(fields, ids.size)) world.half = *h;
    } else if (const f32* r = value_in<f32>(fields, ids.size)) {
        world.half = {*r, *r, *r};
    }
    return world;
}

GoalZone goal_zone_stored(const PlacementPoses& poses, const model::Actor& actor, const GoalZoneSpec& spec, const GoalZone& world) {
    GoalZone stored = world;
    stored.half = {std::max(world.half.x, 0.f), std::max(world.half.y, 0.f), std::max(world.half.z, 0.f)};
    if (spec.shape == GoalZoneShape::Sphere) stored.half = {stored.half.x, stored.half.x, stored.half.x};
    if (g_mutant != GoalZoneMutant::WorldSpace && export_carries(poses, actor)) {
        const Trs  ref = poses.reference_pose(actor);
        const Trs& now = actor.transform;
        const Quat turn = inspect::quat_mul(now.rot, conjugate(ref.rot));
        const f32  grow = codecs::largest_scale_ratio(ref, now);
        stored.centre = codecs::carry_point(now, ref, world.centre);
        stored.rotation = inspect::quat_mul(conjugate(turn), world.rotation);
        if (grow > 0.f) stored.half = {stored.half.x / grow, stored.half.y / grow, stored.half.z / grow};
    }
    stored.used = zone_used(spec.shape, stored.half);
    return stored;
}

std::vector<std::pair<FieldId, model::FieldValue>> goal_zone_writes(const model::ComponentInstance& comp, const GoalZoneSpec& spec,
                                                                   const GoalZone& stored) {
    std::vector<std::pair<FieldId, model::FieldValue>> writes;
    const auto write = [&](std::optional<FieldId> id, registry::ValueKind kind, auto value) {
        if (!id) return;
        const model::FieldValue* current = stored_value(comp, id);
        const auto*              held = current ? std::get_if<decltype(value)>(&current->v) : nullptr;
        if (held != nullptr && same_bits(*held, value)) return;
        writes.push_back({*id, {held != nullptr ? current->kind : kind, value}});
    };
    const ZoneFields& ids = zone_fields(spec);
    write(ids.centre, registry::ValueKind::Vec3, stored.centre);
    if (spec.shape == GoalZoneShape::Box) {
        write(ids.rotation, registry::ValueKind::Quat, stored.rotation);
        write(ids.size, registry::ValueKind::Vec3, stored.half);
    } else {
        write(ids.size, registry::ValueKind::F32, stored.half.x);
    }
    return writes;
}

void set_goal_zone_mutant(GoalZoneMutant mutant) noexcept { g_mutant = mutant; }

}  // namespace echo::ui
