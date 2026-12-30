// PH0: the physics-object tables. Offsets and kinds are the [WIN] inspectors', each
// read at the call that names the field; names cross-checked against the libr15 inspectors.
//
//   CPhysicsCR   SPhysicsCD::SProperties
//   CR15BounceCR   SR15BounceCD::SProperties
//   CR15NetPhysicsCR   SR15NetPhysicsCD::SProperties
//   CR15TouchInteractCR   SR15TouchInteractCD::SProperties
//   CR15NetTouchInteractCR   SR15NetTouchInteractCD::SProperties
//   CR15NetFrisbeeTrailCR   SR15NetFrisbeeTrailCD::SProperties
//   CR15NetPooledActorCR   SR15NetPooledActorCD::SProperties
//   CR15RigidAttachConstraintCR SR15RigidAttachConstraintCD::SProperties
//   CR15NetGhostLODCR   CSet<SR15NetGhostLODCD::SGhostCustomEntry> `custom`
//   CR15ImpulseToHandTouchTypeCR  header only; its one flag is UseWorldSpaceGhostHands (0x10)
//
// A 4-byte hole after a 4-byte last member is alignment fill the inspector does not reflect; it
// is carried as a named field because a byte we do not model is a byte we cannot re-author.

#include "physics_layouts.hpp"

#include <echo/spec-registry/physics_tables.hpp>

namespace echo::registry {
namespace detail {
namespace {

using VK = ValueKind;

#define ECHO_PH0_BASE_FIELDS                                          \
    {kFieldInstanceName, "name",            VK::Sym, 0x00, 8},        \
    {kFieldActorNodeId,  "actornodeid",     VK::Sym, 0x08, 8},        \
    {FieldId{16},        "actorid",         VK::U32, 0x10, 2},        \
    {FieldId{17},        "numpooled",       VK::U32, 0x12, 2},        \
    {FieldId{18},        "lookup_flags",    VK::U32, 0x14, 4},        \
    {FieldId{19},        "component_flags", VK::U32, 0x18, 4},        \
    {FieldId{20},        "props_pad28",     VK::U32, 0x1C, 4}

// component_flags 0x10 Standalone, 0x20 UseInstanceModel, 0x40 NeverPullFromPhysics,
// 0x80 NoWarpDuringTranslate, 0x100 UseInitPriority, 0x200 UseInitMass, 0x400 UseInitIntegration,
// 0x800 InitIntegration. `assetname` is the body reference; ~0 on every stock row means "the
// actor's own model" (the body itself lives in that model's CPhysicsResource, PH4).
constexpr FieldSpec kPhysicsFields[] = {
    ECHO_PH0_BASE_FIELDS,
    {FieldId{21}, "initpriority", VK::F32, 0x20, 4},
    {FieldId{22}, "initmass",     VK::F32, 0x24, 4},
    {FieldId{23}, "assetname",    VK::Sym, 0x28, 8},
};

// component_flags 0x10 BounceLikeABall, 0x20 LerpPerpendicularRestitution.
constexpr FieldSpec kBounceFields[] = {
    ECHO_PH0_BASE_FIELDS,
    {FieldId{21}, "parallelrestitution",           VK::F32, 0x20, 4},
    {FieldId{22}, "perpendicularrestitution",      VK::F32, 0x24, 4},
    {FieldId{23}, "perpendicularrestitutionbegin", VK::F32, 0x28, 4},
    {FieldId{24}, "perpendicularrestitutionend",   VK::F32, 0x2C, 4},
};

// component_flags 0x10 Transferable, 0x20 EnableTimeOffset, 0x40 PhysicsSmoothing.
constexpr FieldSpec kNetPhysicsFields[] = {
    ECHO_PH0_BASE_FIELDS,
    {FieldId{21}, "mode",           VK::U32, 0x20, 4},
    {FieldId{22}, "timeoffsetgoal", VK::F32, 0x24, 4},
};

// component_flags 0x10/0x20 Attach/DetachHandEventGlobal, 0x40 OverrideCanMove, 0x80
// CantMovePlayer, 0x100 OverrideMass, 0x200 AngularGripBreak, 0x400 IgnoreHeadHandRaycast,
// 0x800 HeldIfChildIsHeld.
constexpr FieldSpec kTouchInteractFields[] = {
    ECHO_PH0_BASE_FIELDS,
    {FieldId{21}, "attachhandevent",         VK::Sym, 0x20, 8},
    {FieldId{22}, "detachhandevent",         VK::Sym, 0x28, 8},
    {FieldId{23}, "moveablepriority",        VK::U32, 0x30, 4},
    {FieldId{24}, "distancequery",           VK::F32, 0x34, 4},
    {FieldId{25}, "playertoobjectmassratio", VK::F32, 0x38, 4},
    {FieldId{26}, "gripbreakangle",          VK::F32, 0x3C, 4},
};

// component_flags 0x10 StealOnGrab, 0x20 StealOnContact, 0x40 ResetOnIdle.
constexpr FieldSpec kNetTouchInteractFields[] = {
    ECHO_PH0_BASE_FIELDS,
    {FieldId{21}, "resetonidletime", VK::F32, 0x20, 4},
    {FieldId{22}, "pad36",           VK::U32, 0x24, 4},
};

constexpr FieldSpec kNetFrisbeeTrailFields[] = {
    ECHO_PH0_BASE_FIELDS,
    {FieldId{21}, "material",   VK::Sym, 0x20, 8},
    {FieldId{22}, "attachment", VK::Sym, 0x28, 8},
};

// Both inspected as a 64-bit integer.
constexpr FieldSpec kNetPooledActorFields[] = {
    ECHO_PH0_BASE_FIELDS,
    {FieldId{21}, "numcustomparams", VK::U64, 0x20, 8},
};

// component_flags 0x10 StartDetached.
constexpr FieldSpec kRigidAttachFields[] = {
    ECHO_PH0_BASE_FIELDS,
    {FieldId{21}, "overridepriorityrelationship", VK::U64, 0x20, 8},
};

constexpr FieldSpec kGhostLodFields[]     = {ECHO_PH0_BASE_FIELDS};
constexpr FieldSpec kImpulseToHandFields[] = {ECHO_PH0_BASE_FIELDS};

#undef ECHO_PH0_BASE_FIELDS

// SR15NetGhostLODCD::SGhostCustomEntry, 16 B: `componenttype` at -16 and `component` at -8 from
// the element's end in the inspector.
constexpr FieldSpec kGhostCustomEntryFields[] = {
    {FieldId{16}, "componenttype", VK::Sym, 0, 8},
    {FieldId{17}, "component",     VK::Sym, 8, 8},
};
constexpr ElementSpec kChildElements[] = {
    {"SR15NetGhostLODCD::SGhostCustomEntry", 16, 8, kGhostCustomEntryFields, {}, {}},
};
constexpr ChildTableSpec kGhostLodChildren[] = {{"custom", 0x20, 0}};

constexpr ElementSpec kPhysicsRecord{"SPhysicsCD::SProperties", 48, 8, kPhysicsFields, {}, {}};
constexpr ElementSpec kBounceRecord{"SR15BounceCD::SProperties", 48, 8, kBounceFields, {}, {}};
constexpr ElementSpec kNetPhysicsRecord{"SR15NetPhysicsCD::SProperties", 40, 8, kNetPhysicsFields, {}, {}};
constexpr ElementSpec kTouchInteractRecord{"SR15TouchInteractCD::SProperties", 64, 8,
                                           kTouchInteractFields, {}, {}};
constexpr ElementSpec kNetTouchInteractRecord{"SR15NetTouchInteractCD::SProperties", 40, 8,
                                              kNetTouchInteractFields, {}, {}};
constexpr ElementSpec kNetFrisbeeTrailRecord{"SR15NetFrisbeeTrailCD::SProperties", 48, 8,
                                             kNetFrisbeeTrailFields, {}, {}};
constexpr ElementSpec kNetPooledActorRecord{"SR15NetPooledActorCD::SProperties", 40, 8,
                                            kNetPooledActorFields, {}, {}};
constexpr ElementSpec kRigidAttachRecord{"SR15RigidAttachConstraintCD::SProperties", 40, 8,
                                         kRigidAttachFields, {}, {}};
constexpr ElementSpec kGhostLodRecord{"SR15NetGhostLODCD::SProperties", 88, 8, kGhostLodFields,
                                      kGhostLodChildren, {}};
constexpr ElementSpec kImpulseToHandRecord{"SR15ImpulseToHandTouchTypeCD::SProperties", 32, 8,
                                           kImpulseToHandFields, {}, {}};

constexpr FlatTable kTables[] = {
    {kPhysicsType, "CComponentResource<NRadEngine::SPhysicsCD,0> = CTableXT<SProperties>",
     &kPhysicsRecord},
    {kBounceType, "CComponentResource<NRadGame::SR15BounceCD,0> = CTableXT<SProperties>",
     &kBounceRecord},
    {kNetPhysicsType, "CComponentResource<NRadGame::SR15NetPhysicsCD,0> = CTableXT<SProperties>",
     &kNetPhysicsRecord},
    {kTouchInteractType,
     "CComponentResource<NRadGame::SR15TouchInteractCD,0> = CTableXT<SProperties>",
     &kTouchInteractRecord},
    {kNetTouchInteractType,
     "CComponentResource<NRadGame::SR15NetTouchInteractCD,0> = CTableXT<SProperties>",
     &kNetTouchInteractRecord},
    {kNetFrisbeeTrailType,
     "CComponentResource<NRadGame::SR15NetFrisbeeTrailCD,0> = CTableXT<SProperties>",
     &kNetFrisbeeTrailRecord},
    {kNetPooledActorType,
     "CComponentResource<NRadGame::SR15NetPooledActorCD,0> = CTableXT<SProperties>",
     &kNetPooledActorRecord},
    {kRigidAttachType,
     "CComponentResource<NRadGame::SR15RigidAttachConstraintCD,0> = CTableXT<SProperties>",
     &kRigidAttachRecord},
    {kNetGhostLodType, "CComponentResource<NRadGame::SR15NetGhostLODCD,0> = CTableXT<SProperties>",
     &kGhostLodRecord},
    {kImpulseToHandType,
     "CComponentResource<NRadGame::SR15ImpulseToHandTouchTypeCD,0> = CTableXT<SProperties>",
     &kImpulseToHandRecord},
};

constexpr std::string_view kRegisteredNames[] = {
    kPhysicsType,         kBounceType,         kNetPhysicsType,  kTouchInteractType,
    kNetTouchInteractType, kNetFrisbeeTrailType, kNetPooledActorType, kRigidAttachType,
    kNetGhostLodType,     kImpulseToHandType,
};

constexpr std::string_view kStackNames[] = {
    kPhysicsType,          kBounceType,          kNetPhysicsType,     kTouchInteractType,
    kNetTouchInteractType, kNetFrisbeeTrailType, kNetPooledActorType, kRigidAttachType,
    kNetGhostLodType,      kImpulseToHandType,   kNetIdType,          kFrisbeeType,
    kFlagType,
};

}  // namespace

std::span<const FlatTable>   physics_tables() noexcept { return kTables; }
std::span<const ElementSpec> physics_child_elements() noexcept { return kChildElements; }

}  // namespace detail

std::span<const std::string_view> physics_type_names() noexcept { return detail::kStackNames; }
std::span<const std::string_view> ph0_registered_type_names() noexcept {
    return detail::kRegisteredNames;
}

}  // namespace echo::registry
