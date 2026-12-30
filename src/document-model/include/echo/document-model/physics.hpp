#pragma once

// PH0: a physics object as typed reads over the decoded physics tables
// The rows are ordinary components of the actor, so a
// duplicate, a delete and an undo carry them like any other row; this facade names which rows
// belong to the stack and reads the per-level tunables. The body itself (mass, friction, damping)
// lives in the model's CPhysicsResource; only the reference to it (`assetname`) is here.

#include <optional>
#include <span>
#include <string_view>
#include <vector>

#include <echo_contracts.hpp>

namespace echo::model::physics {

// CPhysicsCR component_flags.
inline constexpr u32 kUseInstanceModel = 0x20;
inline constexpr u32 kUseInitMass      = 0x200;
// CR15BounceCR component_flags.
inline constexpr u32 kBounceLikeABall  = 0x10;
inline constexpr u32 kLerpPerpendicular = 0x20;
// CR15TouchInteractCR component_flags.
inline constexpr u32 kAngularGripBreak = 0x200;
// CR15NetPhysicsCR component_flags.
inline constexpr u32 kTransferable     = 0x10;
// CR15NetTouchInteractCR component_flags.
inline constexpr u32 kStealOnGrab      = 0x10;
inline constexpr u32 kStealOnContact   = 0x20;
inline constexpr u32 kResetOnIdle      = 0x40;
// The `assetname` every stock row carries: take the body from the actor's own model.
inline constexpr u64 kBodyFromModel    = ~0ull;

// Whether a component system is one of the physics stack's tables (physics_type_names()).
bool is_physics_system(CsNameHash) noexcept;

// The actor's physics-stack rows, in the actor's component order. Empty for a non-physics actor.
std::vector<const ComponentInstance*> components(const Actor&);

// The field id of `field` in `type_name`'s layout, for writes through the Editor; nullopt when
// either name is unknown.
std::optional<FieldId> field_id(std::string_view type_name, std::string_view field) noexcept;

bool has_body(const Actor&) noexcept;        // CPhysicsCR
bool is_networked(const Actor&) noexcept;    // CPhysicsCR + CR15NetPhysicsCR: a synced dynamic object
bool is_grabbable(const Actor&) noexcept;    // CR15TouchInteractCR
// The grab stack: the rows hands need to pick an object up and hand it between players
// (TouchInteract, NetTouchInteract, SyncGrab, ImpulseToHandTouchType). Grabbable on copies them from
// a grabbable object; off removes every one.
bool is_grab_system(CsNameHash) noexcept;

// What kind of object Grabbable-on takes grab rows from when the object never had its own: a disc
// (CR15FrisbeeCR) from a disc, a ball (CR15BounceCR BounceLikeABall) from a ball.
enum class GrabClass : u8 { Other, Ball, Disc };
GrabClass grab_class(const Actor&);

struct Body {
    u32      component_flags{};
    f32      initpriority{};
    f32      initmass{};
    Symbol64 assetname{};   // kBodyFromModel, or the CPhysicsResource the body is taken from

    bool                 uses_instance_model() const noexcept { return (component_flags & kUseInstanceModel) != 0; }
    std::optional<f32>   mass_override() const noexcept {
        return (component_flags & kUseInitMass) != 0 ? std::optional<f32>(initmass) : std::nullopt;
    }
};
std::optional<Body> body(const Actor&);
// Editors before c73b086c8 named a body they added (Make movable, Add component) after its object, while scripts address
// every body as ncaPhysics (stock_component_name), so a door's Enable Collision missed it and its collision stayed put.
// On open each such body takes the stock name. An object that also holds an ncaPhysics body not built from its model
// (the Inspector add an older hint asked for) swaps the two names, so scripts reach the body that follows the model.
// Returns how many objects changed.
std::size_t name_bodies_as_scripts_address(Document&);
inline bool g_mutant_bodies_keep_owner_name = false;   // must-fail: the open leaves an owner-named body as it is

struct Bounce {
    u32 component_flags{};
    f32 parallel{};              // parallelrestitution: the "bounciness" the Inspector edits
    f32 perpendicular{};
    f32 perpendicular_begin{};
    f32 perpendicular_end{};

    bool ball_like() const noexcept { return (component_flags & kBounceLikeABall) != 0; }
};
std::optional<Bounce> bounce(const Actor&);

struct NetTouch {
    u32 component_flags{};
    f32 reset_on_idle_seconds{};
};
std::optional<NetTouch> net_touch(const Actor&);

}  // namespace echo::model::physics
