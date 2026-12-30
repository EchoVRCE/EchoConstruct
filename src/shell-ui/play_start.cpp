#include <ui/play_start.hpp>

#include <algorithm>
#include <cmath>
#include <unordered_map>

namespace echo::ui {
namespace gp = model::gameplay;

namespace {

bool moves_with_start(const gp::Spawn& spawn) { return spawn.kind == gp::SpawnKind::Team || spawn.kind == gp::SpawnKind::Primary; }

Quat yaw_rotation(float yaw) { return Quat{0.f, std::sin(yaw * 0.5f), 0.f, std::cos(yaw * 0.5f)}; }

}  // namespace

PlayStartResult apply_play_start(model::Document& copy, const PlayStart& start) {
    PlayStartResult result;
    if (start.kind == PlayStart::Default) return result;

    std::unordered_map<u32, std::size_t> row_of;
    row_of.reserve(copy.actors.size());
    for (std::size_t i = 0; i < copy.actors.size(); ++i) row_of.emplace(static_cast<u32>(copy.actors[i].id), i);

    Trs pose;
    if (start.kind == PlayStart::Spawn) {
        const auto chosen = row_of.find(static_cast<u32>(start.spawn));
        if (chosen == row_of.end()) {
            result.notes.push_back({Severity::Info, "PLAY.START.SPAWN_GONE",
                                    "The spawn point Play was set to start from is no longer in the level, so Play starts from "
                                    "the level's own spawn points.",
                                    std::nullopt, {}, {}});
            return result;
        }
        pose = copy.actors[chosen->second].transform;
    } else {
        pose.pos = start.at;
        pose.rot = yaw_rotation(start.yaw);
    }

    for (const gp::Spawn& spawn : gp::read_gameplay(copy).spawns) {
        if (!moves_with_start(spawn)) continue;
        const auto row = row_of.find(static_cast<u32>(spawn.actor));
        if (row == row_of.end()) continue;
        Trs& at = copy.actors[row->second].transform;
        at.pos = pose.pos;
        at.rot = pose.rot;
        ++result.moved;
    }
    if (result.moved == 0) {
        result.notes.push_back({Severity::Info, "PLAY.START.NO_SPAWNS",
                                "The level has no team spawn points to move, so Play starts where the level puts the player.",
                                std::nullopt, {}, {}});
        return result;
    }
    result.applied = start.kind;
    if (start.kind == PlayStart::Camera) {
        result.notes.push_back({Severity::Warning, "PLAY.START.CAMERA",
                                "Play starts you where the viewport camera is. If the camera is inside a wall or under the "
                                "floor, that is where the game puts you; the saved level is unchanged.",
                                std::nullopt, {}, {}});
    }
    return result;
}

std::vector<SpawnChoice> play_start_spawns(const model::Document& doc) {
    std::vector<SpawnChoice> out;
    for (const gp::Spawn& spawn : gp::read_gameplay(doc).spawns) {
        if (moves_with_start(spawn)) out.push_back({spawn.actor, spawn.team, gp::team_name(spawn.team)});
    }
    return out;
}

std::string_view play_start_chip(PlayStart::Kind kind) {
    switch (kind) {
        case PlayStart::Camera: return "Starting from the camera";
        case PlayStart::Spawn:  return "Starting from the chosen spawn";
        case PlayStart::Default: break;
    }
    return {};
}

}  // namespace echo::ui
