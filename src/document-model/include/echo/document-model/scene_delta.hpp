#pragma once

#include <cstdint>
#include <memory>

#include <echo/document-model/document.hpp>
#include <echo/document-model/slot_shift.hpp>

namespace echo::model {

// What one facade write changed, so a view can update O(changed) instead of rebuilding.
//   ActorAdded / ActorRemoved  the actor row appeared or vanished; an added actor's later writes in
//                              the same batch are folded into its ActorAdded. It may name an actor
//                              removed later in the same batch: consumers must tolerate a null actor()
//   TransformChanged           the actor's WORLD transform or its parent changed. Nothing follows
//                              implicitly: a moved subtree reports one TransformChanged per actor
//   ComponentChanged           components, fields, name, nodeid or visibility of `actor`
//   ResourceChanged            a resource was created, removed or given a new body
//   LookChanged                the PostProcessSettings (look) resource changed
//   LevelChanged               level metadata: the gamemode config, the level name or the parent level
//   LightChanged               `light` was created, removed or rewritten (any field); it may be gone already
//   Reset                      the whole document may differ: rebuild from it
//   SlotsShifted               one system's slot words moved (`shift`); no actor, row or component
//                              otherwise changed. It stands in for one ComponentChanged per renumbered actor
enum class DeltaKind : std::uint8_t {
    ActorAdded, ActorRemoved, TransformChanged, ComponentChanged, ResourceChanged, LookChanged,
    LevelChanged, Reset, LightChanged, SlotsShifted
};

struct SceneDelta {
    DeltaKind  kind{DeltaKind::Reset};
    ActorId    actor{};
    ResourceId resource{};
    LightId    light{};
    std::shared_ptr<const SlotShift> shift;   // SlotsShifted only

    friend bool operator==(const SceneDelta&, const SceneDelta&) = default;
};

}  // namespace echo::model
