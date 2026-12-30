#include <echo/codecs/surface_grab.hpp>

#include <algorithm>
#include <atomic>

namespace echo::codecs {
namespace {

std::atomic<GrabFault> g_fault{GrabFault::None};

bool grab_visible(const BodyFilter& f) { return custom_collision_spec(f).raycast; }

}  // namespace

void set_grab_fault(GrabFault fault) noexcept { g_fault = fault; }

std::string_view grab_class_name(GrabClass c) noexcept {
    switch (c) {
        case GrabClass::Grabbable:   return "grabbable";
        case GrabClass::PushOnly:    return "push_only";
        case GrabClass::PassThrough: return "pass_through";
        case GrabClass::Mixed:       return "mixed";
    }
    return "mixed";
}

bool players_collide(const BodyFilter& f) noexcept {
    const CollisionMatrix stops = collision_matrix(custom_collision_spec(f));
    return stops.blue_team || stops.orange_team || stops.no_team;
}

GrabClass grab_class(const BodyFilter& f) noexcept {
    if (grab_visible(f)) return GrabClass::Grabbable;
    if (players_collide(f) && g_fault != GrabFault::PushReadsPass) return GrabClass::PushOnly;
    return GrabClass::PassThrough;
}

std::vector<BodyFilter> exported_filters(const ActorCollision& c) {
    if (c.source == CollisionSource::None || c.component == nullptr) return {};
    if (const std::optional<CollisionPresetSpec> spec = chosen_collision_spec(*c.component)) {
        if (!spec->solver) return {};
        return {spec->filter};
    }
    if (c.source == CollisionSource::Imported || c.source == CollisionSource::Carried || c.source == CollisionSource::Derived) {
        return {collision_preset_spec(static_cast<u32>(CollisionPreset::BlockAll))->filter};
    }
    return c.shipped;
}

std::optional<GrabClass> actor_grab_class(const ActorCollision& c) {
    if (c.source == CollisionSource::None || c.component == nullptr) return std::nullopt;
    const std::vector<BodyFilter> filters = exported_filters(c);
    if (filters.empty()) return GrabClass::PassThrough;
    const GrabClass first = grab_class(filters.front());
    const bool      same = std::ranges::all_of(filters, [&](const BodyFilter& f) { return grab_class(f) == first; });
    return same ? first : GrabClass::Mixed;
}

GrabEdit plan_grab_edit(const ActorCollision& c, bool grabbable) {
    if (c.source == CollisionSource::None || c.component == nullptr) return {};
    const std::vector<BodyFilter> filters = exported_filters(c);
    if (filters.empty()) {   // No collision: its grabbable twin is the walk-through word
        if (!grabbable) return {GrabEditOutcome::Already};
        return {GrabEditOutcome::Write, CollisionPreset::OverlapGrabbable, collision_preset_spec(static_cast<u32>(CollisionPreset::OverlapGrabbable))->filter};
    }
    if (std::ranges::all_of(filters, [&](const BodyFilter& f) { return grab_visible(f) == grabbable; })) {
        return {GrabEditOutcome::Already};
    }
    if (filters.size() > 1) return {GrabEditOutcome::MixedBodies};
    if (!grabbable && g_fault == GrabFault::OffWritesNone) return {GrabEditOutcome::Write, CollisionPreset::None, {}};
    BodyFilter twin = filters.front();
    if (grabbable && (twin.flags & kChannelBitQueryVisible) != 0) return {GrabEditOutcome::NoStockTwin};   // the disc shields
    twin.flags ^= kChannelBitQueryVisible;
    if (!is_shipped_level_channel(twin.flags) || !is_shipped_level_exclusion(twin.exclusion)) return {GrabEditOutcome::NoStockTwin};
    if (const CollisionPresetSpec* fixed = preset_with_filter(twin)) return {GrabEditOutcome::Write, fixed->preset, twin};
    return {GrabEditOutcome::Write, CollisionPreset::Custom, twin};
}

}  // namespace echo::codecs
