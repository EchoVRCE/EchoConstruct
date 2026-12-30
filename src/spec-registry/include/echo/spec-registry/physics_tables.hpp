#pragma once

// PH0: the component tables that make up a physics object (our notes,
// §1.1). A physics object is an actor with CPhysicsCR (the ncaPhysics binding to its model's body)
// plus a behaviour stack on top; every table here is a flat CTableXT<SProperties> modelled in
// the registry, so decode, Document and encode are the generic CR path.
//
// CR15NetIdCR and CR15FrisbeeCR were already modelled as header-only rows, and CR15FlagCR by X3;
// they are named here because they are part of the stack, not re-registered.

#include <span>
#include <string_view>

namespace echo::registry {

inline constexpr std::string_view kPhysicsType          = "CPhysicsCRWin10";
inline constexpr std::string_view kBounceType           = "CR15BounceCRWin10";
inline constexpr std::string_view kNetPhysicsType       = "CR15NetPhysicsCRWin10";
inline constexpr std::string_view kTouchInteractType    = "CR15TouchInteractCRWin10";
inline constexpr std::string_view kNetTouchInteractType = "CR15NetTouchInteractCRWin10";
inline constexpr std::string_view kNetFrisbeeTrailType  = "CR15NetFrisbeeTrailCRWin10";
inline constexpr std::string_view kNetPooledActorType   = "CR15NetPooledActorCRWin10";
inline constexpr std::string_view kRigidAttachType      = "CR15RigidAttachConstraintCRWin10";
inline constexpr std::string_view kNetGhostLodType      = "CR15NetGhostLODCRWin10";
inline constexpr std::string_view kImpulseToHandType    = "CR15ImpulseToHandTouchTypeCRWin10";
inline constexpr std::string_view kNetIdType            = "CR15NetIdCRWin10";
inline constexpr std::string_view kSyncGrabType         = "CR15SyncGrabCRWin10";

// Every table of a physics object's stack, the ten PH0 registered and the three it reuses.
std::span<const std::string_view> physics_type_names() noexcept;

// The ten PH0 registered, in the order their spec ids were appended to the roster.
std::span<const std::string_view> ph0_registered_type_names() noexcept;

}  // namespace echo::registry
