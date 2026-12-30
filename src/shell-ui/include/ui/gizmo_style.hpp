#pragma once
// UI_GIZMOS §5.1-§5.2 and §3.3 (G0, frozen): the one icon and colour source for gizmos and the Hierarchy's
// marker rows (F13). Data only. Colours are 0xAABBGGRR.
#include <array>
#include <span>

#include <ui/gizmo_model.hpp>

#include "../../../../third_party/lucide/lucide_icons.h"

// The same typedefs as imgui.h (IMGUI_USE_WCHAR32 off), so a file including both still compiles.
typedef unsigned short ImWchar16;
typedef ImWchar16 ImWchar;

namespace echo::ui {

struct GizmoStyle { const char* icon; u32 base_tint; GizmoCategory category; f32 fade_start_m, fade_end_m; };

inline constexpr u32 kGizmoTintTeamBlue    = 0xFFF6823Bu;
inline constexpr u32 kGizmoTintTeamOrange  = 0xFF1673F9u;
inline constexpr u32 kGizmoTintTeamNeutral = 0xFFC8C8C8u;
inline constexpr u32 kGizmoTintWhite       = 0xFFFFFFFFu;
inline constexpr u32 kGizmoTintGold        = 0xFF42C5F5u;
inline constexpr u32 kGizmoTintRed         = 0xFF4444EFu;
inline constexpr u32 kGizmoTintLightGrey   = 0xFFDBD5D1u;
inline constexpr u32 kGizmoTintUiCyan      = 0xFFEED322u;
inline constexpr u32 kGizmoTintPink        = 0xFF9948ECu;
inline constexpr u32 kGizmoTintTan         = 0xFF8CB4D2u;
inline constexpr u32 kGizmoTintGreen       = 0xFF80DE4Au;
inline constexpr u32 kGizmoTintGrey        = 0xFFAFA39Cu;
inline constexpr u32 kGizmoTintNavGreen    = 0xFF99D334u;
inline constexpr u32 kGizmoTintHelperGrey  = 0xFF9E948Bu;
inline constexpr u32 kGizmoTintShapeCyan   = 0xFFD4B606u;
inline constexpr u32 kGizmoTintLightDefault = 0xFFB0F0FFu;   // a light row whose colour is black or not finite
inline constexpr u32 kGizmoSecondaryTarget = 0xFFA6A09Au;   // #9AA0A6: Secondary tints move 50 % toward it

namespace gizmo_style_detail {
using C = GizmoCategory;
inline constexpr std::array<GizmoStyle, static_cast<std::size_t>(GizmoKind::Count)> kStyles{{
    {ICON_LC_USER,                kGizmoTintTeamNeutral,  C::Gameplay,   60.f, 160.f},   // SpawnPoint
    {ICON_LC_GOAL,                kGizmoTintTeamNeutral,  C::Gameplay,   60.f, 160.f},   // Goal
    {ICON_LC_DISC,                kGizmoTintWhite,        C::Gameplay,   60.f, 160.f},   // Disc
    {ICON_LC_HAND,                kGizmoTintGold,         C::Gameplay,   60.f, 160.f},   // GrabPoint
    {ICON_LC_USERS,               kGizmoTintTeamNeutral,  C::Gameplay,   60.f, 160.f},   // TeamObject
    {ICON_LC_LAYERS,              kGizmoTintGold,         C::Gameplay,   60.f, 160.f},   // Platform
    {ICON_LC_TRIANGLE_ALERT,      kGizmoTintRed,          C::Gameplay,   60.f, 160.f},   // KillVolume
    {ICON_LC_TARGET,              kGizmoTintGold,         C::Gameplay,   60.f, 160.f},   // CaptureVolume
    {ICON_LC_SCAN_SEARCH,         kGizmoTintGold,         C::Gameplay,   60.f, 160.f},   // VolumeQuery
    {ICON_LC_FLAG,                kGizmoTintGold,         C::Gameplay,   60.f, 160.f},   // Checkpoint
    {ICON_LC_LIGHTBULB,           kGizmoTintLightDefault, C::Lights,     40.f, 120.f},   // PointLight
    {ICON_LC_FLASHLIGHT,          kGizmoTintLightDefault, C::Lights,     40.f, 120.f},   // SpotLight
    {ICON_LC_SUN,                 kGizmoTintLightDefault, C::Lights,     40.f, 120.f},   // DirectionalLight
    {ICON_LC_SUN_MEDIUM,          kGizmoTintLightDefault, C::Lights,     40.f, 120.f},   // SunLight
    {ICON_LC_VIDEO,               kGizmoTintLightGrey,    C::Cameras,    40.f, 120.f},   // SpectatorCamera
    {ICON_LC_PANEL_TOP,           kGizmoTintUiCyan,       C::Ui,         40.f, 120.f},   // Canvas
    {ICON_LC_SCREEN_SHARE,        kGizmoTintUiCyan,       C::Ui,         40.f, 120.f},   // SharedCanvas
    {ICON_LC_MONITOR,             kGizmoTintUiCyan,       C::Ui,         40.f, 120.f},   // UiPage
    {ICON_LC_MOUSE_POINTER_CLICK, kGizmoTintUiCyan,       C::Ui,         40.f, 120.f},   // Button
    {ICON_LC_EYE,                 kGizmoTintUiCyan,       C::Ui,         40.f, 120.f},   // Billboard
    {ICON_LC_SPARKLES,            kGizmoTintPink,         C::Effects,    25.f,  70.f},   // Effect
    {ICON_LC_STAMP,               kGizmoTintTan,          C::Decals,     20.f,  60.f},   // Decal
    {ICON_LC_VOLUME_2,            kGizmoTintGreen,        C::Sound,      25.f,  70.f},   // Sound
    {ICON_LC_AUDIO_LINES,         kGizmoTintGreen,        C::Sound,      25.f,  70.f},   // AmbientSound
    {ICON_LC_FILE_CODE,           kGizmoTintGrey,         C::Logic,      30.f,  80.f},   // Script
    {ICON_LC_ZAP,                 kGizmoTintGrey,         C::Logic,      30.f,  80.f},   // Event
    {ICON_LC_LIST,                kGizmoTintGrey,         C::Logic,      30.f,  80.f},   // List
    {ICON_LC_POINTER,             kGizmoTintGrey,         C::Logic,      30.f,  80.f},   // Input
    {ICON_LC_BRACES,              kGizmoTintGrey,         C::Logic,      30.f,  80.f},   // Variable
    {ICON_LC_WAYPOINTS,           kGizmoTintNavGreen,     C::Navigation, 30.f,  80.f},   // Waypoint
    {ICON_LC_ROUTE,               kGizmoTintNavGreen,     C::Navigation, 30.f,  80.f},   // Navigation
    {ICON_LC_BOX_SELECT,          kGizmoTintHelperGrey,   C::Helpers,    20.f,  60.f},   // LevelBounds
    {ICON_LC_SCAN,                kGizmoTintHelperGrey,   C::Helpers,    20.f,  60.f},   // Lod
    {ICON_LC_SCAN,                kGizmoTintShapeCyan,    C::Volumes,    60.f, 200.f},   // LodZone: its zone shapes are volumes
    {ICON_LC_EYE_OFF,             kGizmoTintHelperGrey,   C::Helpers,    20.f,  60.f},   // Culling
    {ICON_LC_DOWNLOAD,            kGizmoTintHelperGrey,   C::Helpers,    20.f,  60.f},   // Streaming
    {ICON_LC_SETTINGS,            kGizmoTintHelperGrey,   C::Helpers,    20.f,  60.f},   // Config
    {ICON_LC_DOT,                 kGizmoTintHelperGrey,   C::Helpers,    20.f,  60.f},   // BareTransform
    {"",                          kGizmoTintShapeCyan,    C::Volumes,    60.f, 200.f},   // ShapeGroup: wires only
    {ICON_LC_CIRCLE_DOT,          kGizmoTintGrey,         C::Other,      25.f,  70.f},   // Other
}};
}  // namespace gizmo_style_detail

inline const GizmoStyle& gizmo_style(GizmoKind kind) noexcept {
    const auto at = static_cast<std::size_t>(kind);
    return gizmo_style_detail::kStyles[at < gizmo_style_detail::kStyles.size() ? at : static_cast<std::size_t>(GizmoKind::Other)];
}
// Every icon's codepoint, sorted and unique (a list of characters, not an ImGui range list).
std::span<const ImWchar> gizmo_icon_codepoints() noexcept;
inline constexpr u32 kDefaultGizmoCategories = (1u << kGizmoCategoryCount) - 1;   // Rev 2: every category on

}  // namespace echo::ui
