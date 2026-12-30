#pragma once

// K1b-a: the fifteen flat combat component-record tables (FROMSCRATCH_PLAN §10, K-2), each a
// CTableXT<SProperties> modelled in the registry, so decode, Document and encode are the generic
// CR path. References to other actors are stored by name (full 64-bit nodeids, K-3) and typed
// `Sym` at the measured offsets only: NetGun +0x50 / +0x68 and AutoTarget +0x50.

#include <span>
#include <string_view>

namespace echo::registry {

inline constexpr std::string_view kNetGunType             = "CR15NetGunCRWin10";
inline constexpr std::string_view kNetBulletType          = "CR15NetBulletCRWin10";
inline constexpr std::string_view kNetMagazineType        = "CR15NetMagazineCRWin10";
inline constexpr std::string_view kNetExplosionType       = "CR15NetExplosionCRWin10";
inline constexpr std::string_view kNetAimAssistType       = "CR15NetAimAssistCRWin10";
inline constexpr std::string_view kNetKillTickerType      = "CR15NetKillTickerCRWin10";
inline constexpr std::string_view kNetDynamicCoverType    = "CR15NetDynamicCoverCRWin10";
inline constexpr std::string_view kNetAutoTargetType      = "CR15NetAutoTargetCRWin10";
inline constexpr std::string_view kNetFollowPlayerType    = "CR15NetFollowPlayerCRWin10";
inline constexpr std::string_view kNetDamageableType      = "CR15NetDamageableCRWin10";
inline constexpr std::string_view kNetDebugDrawType       = "CR15NetDebugDrawCRWin10";
inline constexpr std::string_view kNetSensorTargetType    = "CR15NetSensorTargetCRWin10";
inline constexpr std::string_view kCollisionType          = "CR15CollisionCRWin10";
inline constexpr std::string_view kDampenerType           = "CR15DampenerCRWin10";
inline constexpr std::string_view kParentedConstraintType = "CR15ParentedConstraintCRWin10";

// The fifteen, in the order their spec ids were appended to the roster.
std::span<const std::string_view> combat_registered_type_names() noexcept;

}  // namespace echo::registry
