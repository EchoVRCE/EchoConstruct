// VAL.ZONE.PLACE_UNSURE: a trigger zone of an older project whose centre was typed as world numbers or as numbers
// around its object; the project does not say which (codecs/zone_frames.hpp). It stays where it worked until answered.
#include <algorithm>
#include <span>
#include <string>
#include <vector>

#include <echo/codecs/zone_frames.hpp>
#include <echo/spec-registry/registry.hpp>
#include <ui/controller.hpp>
#include <ui/finding_producers.hpp>
#include <ui/fix_registry.hpp>
#include <ui/preflight.hpp>

namespace echo::ui {
namespace {

void unsure_zones(const ProducerInput& in, std::vector<PreflightFinding>& add) {
    const std::size_t before = add.size();
    for (const model::Actor& actor : in.doc.actors) {
        if (std::ranges::none_of(actor.components, codecs::zone_is_unsure)) continue;
        PreflightFinding& f = add.emplace_back();
        f.severity = Severity::Warning;
        f.code = "VAL.ZONE.PLACE_UNSURE";
        f.message = "An older version saved this trigger zone without saying whether its numbers are a place in the map or a place around its object. "
                    "It works in the game where the map view draws it.";
        f.actors = {actor.id};
        f.fix = PreflightFix::ZoneOnObject;
        f.fix_label = "It belongs to its object";
    }
    const std::size_t found = add.size() - before;
    if (found < 2) return;
    for (PreflightFinding& f : std::span(add).subspan(before)) {
        f.alt_fix = PreflightFix::AllZonesOnObjects;
        f.alt_fix_label = "All " + std::to_string(found) + " belong to their objects";
    }
}

Status hang_on_objects(EditorController& c, std::span<const model::Actor* const> actors, std::string label) {
    std::vector<FieldWrite> writes;
    for (const model::Actor* actor : actors)
        for (std::size_t i = 0; actor != nullptr && i < actor->components.size(); ++i)
            if (codecs::zone_is_unsure(actor->components[i]))
                writes.push_back({actor->id, static_cast<int>(i), registry::kFieldZoneReference, codecs::zone_reference_value(Trs{})});
    return c.commit_component_fields(writes, std::move(label));
}

Status hang_these(EditorController& c, const PreflightFinding& f) {
    std::vector<const model::Actor*> actors;
    for (const ActorId id : f.actors) actors.push_back(model::find_actor(c.document(), id));
    return hang_on_objects(c, actors, "Zone belongs to its object");
}

Status hang_all(EditorController& c, const PreflightFinding&) {
    std::vector<const model::Actor*> actors;
    for (const model::Actor& actor : c.document().actors) actors.push_back(&actor);
    return hang_on_objects(c, actors, "Zones belong to their objects");
}

const FindingProducerRegistration kProducer{"zone-place", unsure_zones};
// Never under Fix all safe: only the maker knows which of the two places is meant.
const FixHandlerRegistration kThese{PreflightFix::ZoneOnObject, hang_these};
const FixHandlerRegistration kAll{PreflightFix::AllZonesOnObjects, hang_all};

}  // namespace
}  // namespace echo::ui
