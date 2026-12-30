#pragma once

#include <echo/document-model/document.hpp>
#include <echo/foundation/primitives.hpp>
#include <echo/persistence/edit_ops.hpp>
#include <ui/script_instances.hpp>

#include <optional>
#include <string>

namespace echo::ui {

// Big enough to walk into; the box handles resize it.
inline constexpr Vec3 kTriggerVolumeHalf{2.f, 1.5f, 2.f};

// A new object with nothing on it but the stock actor-table row, copied from the level's barest
// object (fewest components), so new components have a host. Refuses a level with no actors.
Result<persist::ActorTemplate> bare_actor_template(const model::Document&, std::string name);

// A new object to host a placed component (trigger volume, ambient sound, sound point, particle effect):
// the stock actor-table row plus one CTransformCR row with no parent transform and no model, both copied
// from the barest object that has them. Every stock owner of those components carries a transform (672 of
// 672 CEventCR, 20 of 20 CAmbientSoundCR), and the game fails the level load when an ambient sound has
// none. Refuses a level with no such object.
Result<persist::ActorTemplate> placed_actor_template(const model::Document&, std::string name);

// Objects an editor before 12-05 placed: a host of a placed component with no transform (the game fails the level
// load on such an ambient sound), whose volume rows may also hold component_flags 0 where stock rows hold a flag.
// No stock object is listed: every stock owner of a placed component carries a transform.
std::vector<ActorId> placed_objects_needing_repair(const model::Document&);

// The steps that give `actor` what a new placed object gets and it lacks: the transform row of `placed` (a
// placed_actor_template) and the stock component_flags (codecs::stock_component_flags, which default_record_fields
// seats). Authored against `doc` as it stands: apply them before authoring the next object's.
Result<std::vector<persist::AuthoredCommand>> author_placed_object_repair(const model::Document&, ActorId actor,
                                                                          const persist::ActorTemplate& placed);

// A CEventCR row (stock defaults, no events picked yet) holding one box of kTriggerVolumeHalf
// centred on its object.
Result<model::ComponentInstance> trigger_volume_component();

// Must-fail lever for place_tools_tests: the row is made without its box. Production never sets it.
void set_trigger_volume_without_box_for_test(bool) noexcept;
// Must-fail lever: the row keeps CEventCR's stock enter/exit events instead of None.
void set_trigger_volume_stock_events_for_test(bool) noexcept;

// Teleports and spawn orbs both run this script ("spawn orb and spawn access"); its actordata row L0 is
// where the player arrives.
inline constexpr u64 kSpawnOrbScript = 0xE57332952E1CD478;
inline constexpr f32 kTeleportDestinationOffset = 4.f;   // new destination beside the new orb, metres along x

struct OrbDestination {
    Symbol64 instance{};    // the orb's CScriptCR row
    script::ParamKey param{};   // the L0 row
    u64      target{};      // nodeid of the destination actor
    u32      target_type{};
};
// The first actordata row (L0) of `orb`'s spawn-orb script; nullopt when it runs none with an actor row.
std::optional<OrbDestination> orb_destination(const model::Document&, ActorId orb);

struct TeleportParts {
    persist::ActorTemplate orb;           // a stock spawn orb, rows as stock
    persist::ActorTemplate destination;   // that orb's stock destination locator
};
// Copies of the level's first spawn orb whose destination is in the level. Refuses a level without one.
Result<TeleportParts> teleport_parts(const model::Document&);

// Points `orb`'s destination (actordata L0) at the actor whose nodeid is `locator`.
Result<persist::AuthoredCommand> author_orb_destination(const model::Document&, ActorId orb, u64 locator);
// Must-fail lever: author_orb_destination rewrites the stock destination. Production never sets it.
void set_orb_keeps_stock_destination_for_test(bool) noexcept;

}  // namespace echo::ui
