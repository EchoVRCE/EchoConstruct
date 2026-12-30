#pragma once
// The features.tsv keys (FW design 1.2 B, 2.0 item 10): one constant per row, so a misspelt key is a compile error and
// no packet edits a shared list. echo_data_check requires every key here to have a row and every row a key.
#include <array>
#include <string_view>

namespace echo::ui::feature_keys {

inline constexpr std::string_view kScreensOwnPictures      = "screens.own_pictures";
inline constexpr std::string_view kScreensMoreShapes       = "screens.more_shapes";
inline constexpr std::string_view kScreensLiteralPlacement = "screens.literal_placement";
inline constexpr std::string_view kRenderKioskModel        = "render.kiosk_model";
inline constexpr std::string_view kCosmeticsCopy           = "cosmetics.copy";
inline constexpr std::string_view kModelsLods              = "models.lods";
inline constexpr std::string_view kTubesMoveWhole          = "tubes.move_whole";
inline constexpr std::string_view kTubesFlightPath         = "tubes.flight_path";
inline constexpr std::string_view kPartLevelMusic          = "part.level_music";
inline constexpr std::string_view kPartTeleportPlayer      = "part.teleport_player_on_event";
inline constexpr std::string_view kPartEnableOnEvent       = "part.enable_on_event";
inline constexpr std::string_view kPartDisableOnEvent      = "part.disable_on_event";
inline constexpr std::string_view kPartSoundOnEvent        = "part.sound_on_event";
inline constexpr std::string_view kPartResetDisc           = "part.reset_disc_on_event";
inline constexpr std::string_view kPartChassisLoadout      = "part.chassis_loadout";
inline constexpr std::string_view kPartGoalScoring         = "part.goal_scoring_on_event";
inline constexpr std::string_view kPartScoreWhileHeld      = "part.score_while_held";

inline constexpr std::array kAll{
    kScreensOwnPictures, kScreensMoreShapes, kScreensLiteralPlacement, kRenderKioskModel, kCosmeticsCopy, kModelsLods,
    kTubesMoveWhole,     kTubesFlightPath,   kPartLevelMusic,          kPartTeleportPlayer, kPartEnableOnEvent,
    kPartDisableOnEvent, kPartSoundOnEvent,  kPartResetDisc,           kPartChassisLoadout, kPartGoalScoring,
    kPartScoreWhileHeld,
};

consteval bool all_unique() {
    for (std::size_t i = 0; i < kAll.size(); ++i) {
        for (std::size_t j = i + 1; j < kAll.size(); ++j) {
            if (kAll[i] == kAll[j]) return false;
        }
    }
    return true;
}
static_assert(all_unique(), "two feature keys share a spelling");

}  // namespace echo::ui::feature_keys
