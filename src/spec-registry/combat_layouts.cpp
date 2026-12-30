// K1b-a: the flat combat tables. Offsets and kinds are the [WIN] inspectors' (
// SProperties::Inspect<CJsonInspectorRead>), each read at the call that names the field.
//
//   CR15NetAimAssistCR
//   CR15NetAutoTargetCR
//   CR15NetBulletCR
//   CR15NetDamageableCR
//   CR15NetExplosionCR
//   CR15NetFollowPlayerCR
//   CR15NetGunCR
//   CR15NetMagazineCR
//   CR15CollisionCR
//   CR15DampenerCR
//   KillTicker, DynamicCover, SensorTarget, DebugDraw, ParentedConstraint: 32-byte records, the
//   component header alone (stride 32 on every stock file).
//
// Field kinds are by the inspector helper each field goes through: f32, CSymbol64, 64-bit integer,
// 32-bit integer, C3Vector, CAssetName, CTransform {Orientation, Position, Scale},
// SActorComponentPair {actor = CncaConnection{nodeid, type}, component}.
// A 4-byte hole the inspector does not reflect is carried as a named field, as in PH0.

#include "combat_layouts.hpp"

#include <echo/spec-registry/combat_tables.hpp>

#include <array>
#include <iterator>

namespace echo::registry {
namespace detail {
namespace {

using VK = ValueKind;

#define ECHO_K1BA_BASE_FIELDS                                         \
    {kFieldInstanceName, "name",            VK::Sym, 0x00, 8},        \
    {kFieldActorNodeId,  "actornodeid",     VK::Sym, 0x08, 8},        \
    {FieldId{16},        "actorid",         VK::U32, 0x10, 2},        \
    {FieldId{17},        "numpooled",       VK::U32, 0x12, 2},        \
    {FieldId{18},        "lookup_flags",    VK::U32, 0x14, 4},        \
    {FieldId{19},        "component_flags", VK::U32, 0x18, 4},        \
    {FieldId{20},        "props_pad28",     VK::U32, 0x1C, 4}

// The two actor references are by name: `muzzletransform` names an actor of the same level with
// component rad_hash("ncaTransform"), `bulletinstance` one with component ~0 (600/600 stock rows).
constexpr FieldSpec kGunFields[] = {
    ECHO_K1BA_BASE_FIELDS,
    {FieldId{21}, "ownerslot",                 VK::U64,  0x20,  8},
    {FieldId{22}, "attachjoint",               VK::Sym,  0x28,  8},
    {FieldId{23}, "attachtranslation",         VK::Vec3, 0x30, 12},
    {FieldId{24}, "attachrotation",            VK::Vec3, 0x3C, 12},
    {FieldId{25}, "type",                      VK::Sym,  0x48,  8},
    {FieldId{26}, "muzzletransform_nodeid",    VK::Sym,  0x50,  8},
    {FieldId{27}, "muzzletransform_type",      VK::U32,  0x58,  4},
    {FieldId{28}, "muzzletransform_pad",       VK::U32,  0x5C,  4},
    {FieldId{29}, "muzzletransform_component", VK::Sym,  0x60,  8},
    {FieldId{30}, "bulletinstance_nodeid",     VK::Sym,  0x68,  8},
    {FieldId{31}, "bulletinstance_type",       VK::U32,  0x70,  4},
    {FieldId{32}, "bulletinstance_pad",        VK::U32,  0x74,  4},
    {FieldId{33}, "bulletinstance_component",  VK::Sym,  0x78,  8},
    {FieldId{34}, "spread",                    VK::F32,  0x80,  4},
    {FieldId{35}, "spreaddistribution",        VK::F32,  0x84,  4},
    {FieldId{36}, "damagequantizer",           VK::Sym,  0x88,  8},
    {FieldId{37}, "playeraccel",               VK::F32,  0x90,  4},
    {FieldId{38}, "playeracceltime",           VK::F32,  0x94,  4},
    {FieldId{39}, "playeraccelmaxvel",         VK::F32,  0x98,  4},
    {FieldId{40}, "attachgunonplayerjoin",     VK::U32,  0x9C,  4},
};

// component_flags 0x10 UseWhizzby, 0x20 DisableTeammateWhizzby, 0x40 UseImpact,
// 0x80 ExplodeOnCollision, 0x100 ExplodeOnDamageableCollision, 0x200 ExplosionScalesWithDamage,
// 0x400 TrailScalesWithDamage, 0x800 UpdateTrailLength, 0x1000 UseTeamParticles,
// 0x2000 KillTrailOnCollision.
constexpr FieldSpec kBulletFields[] = {
    ECHO_K1BA_BASE_FIELDS,
    {FieldId{21}, "distance",             VK::F32, 0x20, 4},
    {FieldId{22}, "lifetime",             VK::F32, 0x24, 4},
    {FieldId{23}, "whizzbyradius",        VK::F32, 0x28, 4},
    {FieldId{24}, "explosionoffsetscale", VK::F32, 0x2C, 4},
    {FieldId{25}, "decalscale",           VK::F32, 0x30, 4},
    {FieldId{26}, "decalfadetime",        VK::F32, 0x34, 4},
    {FieldId{27}, "trailduration",        VK::F32, 0x38, 4},
    {FieldId{28}, "damagescalestart",     VK::F32, 0x3C, 4},
    {FieldId{29}, "damagescaleend",       VK::F32, 0x40, 4},
    {FieldId{30}, "pad68",                VK::U32, 0x44, 4},
    {FieldId{31}, "ricochets",            VK::U64, 0x48, 8},
    {FieldId{32}, "whizzbystartkey",      VK::Sym, 0x50, 8},
    {FieldId{33}, "collisionpfx",         VK::Sym, 0x58, 8},
    {FieldId{34}, "trailpfx",             VK::Sym, 0x60, 8},
    {FieldId{35}, "explosionpfx",         VK::Sym, 0x68, 8},
    {FieldId{36}, "collisionpfx_b",       VK::Sym, 0x70, 8},
    {FieldId{37}, "trailpfx_b",           VK::Sym, 0x78, 8},
    {FieldId{38}, "explosionpfx_b",       VK::Sym, 0x80, 8},
};

// component_flags 0x10 AttachToPayload.
constexpr FieldSpec kMagazineFields[] = {
    ECHO_K1BA_BASE_FIELDS,
    {FieldId{21}, "distance",       VK::F32, 0x20, 4},
    {FieldId{22}, "startcullafter", VK::F32, 0x24, 4},
};

// component_flags 0x10 Stun, 0x20 ForceDropItems, 0x40 NearestOnly, 0x80 DamageSelf,
// 0x100 PlayersOnly, 0x200 Heal, 0x400 Chain, 0x800 IgnoreHitTargets, 0x1000 Friendly,
// 0x2000 IgnoreImmunity.
constexpr FieldSpec kExplosionFields[] = {
    ECHO_K1BA_BASE_FIELDS,
    {FieldId{21}, "neardamageradius",      VK::F32, 0x20, 4},
    {FieldId{22}, "fardamageradius",       VK::F32, 0x24, 4},
    {FieldId{23}, "neardamage",            VK::F32, 0x28, 4},
    {FieldId{24}, "fardamage",             VK::F32, 0x2C, 4},
    {FieldId{25}, "damagefalloffexponent", VK::F32, 0x30, 4},
    {FieldId{26}, "ownerdamagemodifier",   VK::F32, 0x34, 4},
    {FieldId{27}, "pad56",                 VK::U32, 0x38, 4},
    {FieldId{28}, "nearforceradius",       VK::F32, 0x3C, 4},
    {FieldId{29}, "farforceradius",        VK::F32, 0x40, 4},
    {FieldId{30}, "nearforceimpulse",      VK::F32, 0x44, 4},
    {FieldId{31}, "farforceimpulse",       VK::F32, 0x48, 4},
    {FieldId{32}, "forcefalloffexponent",  VK::F32, 0x4C, 4},
    {FieldId{33}, "damagetype",            VK::Sym, 0x50, 8},
    {FieldId{34}, "chainexplosion",        VK::Sym, 0x58, 8},
};

constexpr FieldSpec kAimAssistFields[] = {
    ECHO_K1BA_BASE_FIELDS,
    {FieldId{21}, "enterangle", VK::F32, 0x20, 4},
    {FieldId{22}, "entertime",  VK::F32, 0x24, 4},
    {FieldId{23}, "exitangle",  VK::F32, 0x28, 4},
    {FieldId{24}, "exittime",   VK::F32, 0x2C, 4},
};

// `bulletinstance` names an actor of the same level by name (5/5 stock rows).
constexpr FieldSpec kAutoTargetFields[] = {
    ECHO_K1BA_BASE_FIELDS,
    {FieldId{21}, "maxtargetdistance",          VK::F32,  0x20,  4},
    {FieldId{22}, "firerate",                   VK::F32,  0x24,  4},
    {FieldId{23}, "damage",                     VK::F32,  0x28,  4},
    {FieldId{24}, "bulletspeed",                VK::F32,  0x2C,  4},
    {FieldId{25}, "muzzlerefpoint_orientation", VK::Quat, 0x30, 16},
    {FieldId{26}, "muzzlerefpoint_position",    VK::Vec3, 0x40, 12},
    {FieldId{27}, "muzzlerefpoint_scale",       VK::F32,  0x4C,  4},
    {FieldId{28}, "bulletinstance_nodeid",      VK::Sym,  0x50,  8},
    {FieldId{29}, "bulletinstance_type",        VK::U32,  0x58,  4},
    {FieldId{30}, "bulletinstance_pad",         VK::U32,  0x5C,  4},
    {FieldId{31}, "bulletinstance_component",   VK::Sym,  0x60,  8},
};

constexpr FieldSpec kFollowPlayerFields[] = {
    ECHO_K1BA_BASE_FIELDS,
    {FieldId{21}, "mindist", VK::F32, 0x20, 4},
    {FieldId{22}, "maxdist", VK::F32, 0x24, 4},
};

// component_flags 0x10 HasLocalHealth, 0x20 HasDamageNumbers, 0x40 TakesDamageAfterDeath,
// 0x80 HasHumanBodyParts, 0x100 DoesntAbsorbDamage, 0x200 ExhaustiveVolumeCheck.
constexpr FieldSpec kDamageableFields[] = {
    ECHO_K1BA_BASE_FIELDS,
    {FieldId{21}, "maxshield",           VK::F32, 0x20, 4},
    {FieldId{22}, "maxhealth",           VK::F32, 0x24, 4},
    {FieldId{23}, "regenstartdelaytime", VK::F32, 0x28, 4},
    {FieldId{24}, "fullregenduration",   VK::F32, 0x2C, 4},
    {FieldId{25}, "damageabletype",      VK::Sym, 0x30, 8},
};

constexpr FieldSpec kCollisionFields[] = {
    ECHO_K1BA_BASE_FIELDS,
    {FieldId{21}, "strainevent", VK::Sym, 0x20, 8},
    {FieldId{22}, "impactevent", VK::Sym, 0x28, 8},
    {FieldId{23}, "impactspeed", VK::F32, 0x30, 4},
    {FieldId{24}, "pad52",       VK::U32, 0x34, 4},
};

// component_flags 0x10 ConditionalDampening, 0x20 ConditionalDampeningWhenOffScreen,
// 0x40 ConditionalDampeningWhenDistance, 0x80 PooledDampening.
constexpr FieldSpec kDampenerFields[] = {
    ECHO_K1BA_BASE_FIELDS,
    {FieldId{21}, "lineardecel",                       VK::F32, 0x20, 4},
    {FieldId{22}, "angulardecel",                      VK::F32, 0x24, 4},
    {FieldId{23}, "conditionaldampeningoffscreentime", VK::F32, 0x28, 4},
    {FieldId{24}, "conditionaldampeningdistance",      VK::F32, 0x2C, 4},
    {FieldId{25}, "conditionallineardecel",            VK::F32, 0x30, 4},
    {FieldId{26}, "conditionalangulardecel",           VK::F32, 0x34, 4},
    {FieldId{27}, "pooledlineardecel",                 VK::F32, 0x38, 4},
    {FieldId{28}, "pooledangulardecel",                VK::F32, 0x3C, 4},
};

constexpr FieldSpec kHeaderOnlyFields[] = {ECHO_K1BA_BASE_FIELDS};

#undef ECHO_K1BA_BASE_FIELDS

constexpr ElementSpec kGunRecord{"SR15NetGunCD::SProperties", 160, 8, kGunFields, {}, {}};
constexpr ElementSpec kBulletRecord{"SR15NetBulletCD::SProperties", 136, 8, kBulletFields, {}, {}};
constexpr ElementSpec kMagazineRecord{"SR15NetMagazineCD::SProperties", 40, 8, kMagazineFields, {}, {}};
constexpr ElementSpec kExplosionRecord{"SR15NetExplosionCD::SProperties", 96, 8, kExplosionFields, {}, {}};
constexpr ElementSpec kAimAssistRecord{"SR15NetAimAssistCD::SProperties", 48, 8, kAimAssistFields, {}, {}};
constexpr ElementSpec kKillTickerRecord{"SR15NetKillTickerCD::SProperties", 32, 8, kHeaderOnlyFields, {}, {}};
constexpr ElementSpec kDynamicCoverRecord{"SR15NetDynamicCoverCD::SProperties", 32, 8, kHeaderOnlyFields,
                                          {}, {}};
constexpr ElementSpec kAutoTargetRecord{"SR15NetAutoTargetCD::SProperties", 104, 8, kAutoTargetFields, {},
                                        {}};
constexpr ElementSpec kFollowPlayerRecord{"SR15NetFollowPlayerCD::SProperties", 40, 8, kFollowPlayerFields,
                                          {}, {}};
constexpr ElementSpec kDamageableRecord{"SR15NetDamageableCD::SProperties", 56, 8, kDamageableFields, {},
                                        {}};
constexpr ElementSpec kDebugDrawRecord{"SR15NetDebugDrawCD::SProperties", 32, 8, kHeaderOnlyFields, {}, {}};
constexpr ElementSpec kSensorTargetRecord{"SR15NetSensorTargetCD::SProperties", 32, 8, kHeaderOnlyFields,
                                          {}, {}};
constexpr ElementSpec kCollisionRecord{"SR15CollisionCD::SProperties", 56, 8, kCollisionFields, {}, {}};
constexpr ElementSpec kDampenerRecord{"SR15DampenerCD::SProperties", 64, 8, kDampenerFields, {}, {}};
constexpr ElementSpec kParentedConstraintRecord{"SR15ParentedConstraintCD::SProperties", 32, 8,
                                                kHeaderOnlyFields, {}, {}};

#define ECHO_K1BA_STRUCT(cd) "CComponentResource<NRadGame::" cd ",0> = CTableXT<SProperties>"

constexpr FlatTable kTables[] = {
    {kNetGunType, ECHO_K1BA_STRUCT("SR15NetGunCD"), &kGunRecord},
    {kNetBulletType, ECHO_K1BA_STRUCT("SR15NetBulletCD"), &kBulletRecord},
    {kNetMagazineType, ECHO_K1BA_STRUCT("SR15NetMagazineCD"), &kMagazineRecord},
    {kNetExplosionType, ECHO_K1BA_STRUCT("SR15NetExplosionCD"), &kExplosionRecord},
    {kNetAimAssistType, ECHO_K1BA_STRUCT("SR15NetAimAssistCD"), &kAimAssistRecord},
    {kNetKillTickerType, ECHO_K1BA_STRUCT("SR15NetKillTickerCD"), &kKillTickerRecord},
    {kNetDynamicCoverType, ECHO_K1BA_STRUCT("SR15NetDynamicCoverCD"), &kDynamicCoverRecord},
    {kNetAutoTargetType, ECHO_K1BA_STRUCT("SR15NetAutoTargetCD"), &kAutoTargetRecord},
    {kNetFollowPlayerType, ECHO_K1BA_STRUCT("SR15NetFollowPlayerCD"), &kFollowPlayerRecord},
    {kNetDamageableType, ECHO_K1BA_STRUCT("SR15NetDamageableCD"), &kDamageableRecord},
    {kNetDebugDrawType, ECHO_K1BA_STRUCT("SR15NetDebugDrawCD"), &kDebugDrawRecord},
    {kNetSensorTargetType, ECHO_K1BA_STRUCT("SR15NetSensorTargetCD"), &kSensorTargetRecord},
    {kCollisionType, ECHO_K1BA_STRUCT("SR15CollisionCD"), &kCollisionRecord},
    {kDampenerType, ECHO_K1BA_STRUCT("SR15DampenerCD"), &kDampenerRecord},
    {kParentedConstraintType, ECHO_K1BA_STRUCT("SR15ParentedConstraintCD"), &kParentedConstraintRecord},
};

#undef ECHO_K1BA_STRUCT

constexpr auto kRegisteredNames = [] {
    std::array<std::string_view, std::size(kTables)> names{};
    for (std::size_t i = 0; i < names.size(); ++i) names[i] = kTables[i].type_name;
    return names;
}();

}  // namespace

std::span<const FlatTable> combat_tables() noexcept { return kTables; }

}  // namespace detail

std::span<const std::string_view> combat_registered_type_names() noexcept {
    return detail::kRegisteredNames;
}

}  // namespace echo::registry
