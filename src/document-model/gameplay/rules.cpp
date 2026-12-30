#include <echo/document-model/gameplay.hpp>

#include <array>

namespace echo::model::gameplay {
namespace {

// Every stock mpl_* level sits under r14_glb_global_mp, which carries the player bodies, HUD and
// net actors (BUILD_AND_PLAY.md s4); the gametypes are the ones reached in-game offline (s5).
constexpr std::string_view kGlobalMp = "r14_glb_global_mp";
// Every stock combat map sits under the war room, whose spawns 0-4/100-104 serve teams 0/1 and which
// itself sits under global_mp (registry/level_roster.tsv).
constexpr std::string_view kWarRoom = "mpl_combat_war_room";

constexpr std::array kPresets{
    Preset{Mode::Arena, "arena", "Arena", "echo_arena", kGlobalMp,
           "Two teams of players score the disc through the other team's goal."},
    Preset{Mode::Combat, "combat", "Combat", "echo_combat", kWarRoom,
           "Two teams fight with weapons; the combat rules script runs the round."},
    Preset{Mode::Social, "social", "Social", "Social_2.0", kGlobalMp,
           "A lobby: players appear at the social spawn points; no teams, no score."},
};

}  // namespace

std::span<const Preset> presets() noexcept { return kPresets; }

const Preset& preset_of(Mode mode) noexcept {
    for (const Preset& p : kPresets) {
        if (p.mode == mode) return p;
    }
    return kPresets.back();
}

std::optional<Mode> mode_from_key(std::string_view key) noexcept {
    for (const Preset& p : kPresets) {
        if (p.key == key) return p.mode;
    }
    return std::nullopt;
}

}  // namespace echo::model::gameplay
