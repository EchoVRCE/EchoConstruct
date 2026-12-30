#pragma once

// Play from here (TL-02): where the game puts the player when Play starts. A non-default start edits only the
// Play job's own copy of the document; the saved project and every Export ship the level's spawns as they are.

#include <string_view>
#include <vector>

#include <echo/document-model/gameplay.hpp>
#include <ui/controller.hpp>

namespace echo::ui {

struct PlayStart {
    enum Kind : u8 { Default, Camera, Spawn } kind{Default};
    ActorId spawn{};   // Spawn: the spawn point the user picked
    Vec3    at{};      // Camera: the viewport camera's eye
    float   yaw{};     // Camera: radians, 0 looks down +Z, positive turns towards +X (render::FlyCamera)
    bool operator==(const PlayStart&) const = default;
};

struct PlayStartResult {
    PlayStart::Kind    applied{PlayStart::Default};
    std::size_t        moved{};   // spawn points put at the start pose
    std::vector<Issue> notes;     // what the Play log and Issues say about the start
};

// Puts every team and Primary spawn point of `copy` at the chosen pose. Which team the game gives the player on a test
// launch is not known, so all of them move and the player starts there whatever team it is. Protected and other stock
// series are left alone (A16). A Spawn start whose spawn is gone falls back to Default with an Info.
PlayStartResult apply_play_start(model::Document& copy, const PlayStart&);

struct SpawnChoice {
    ActorId                  actor{};
    model::gameplay::Team    team{};
    std::string_view         team_name;
};
// The spawn points the chooser lists, in level order; read once per document revision, never per frame.
std::vector<SpawnChoice> play_start_spawns(const model::Document&);

// The Play card's chip while the start is not Default; empty for Default.
std::string_view play_start_chip(PlayStart::Kind);

}  // namespace echo::ui
