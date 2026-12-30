#pragma once
// Choosing a ready-made mode does the whole job: its zones and its screen are placed and connected, what else it needs
// is brought along, and its script is built. One undo step. UI-free: Map settings, New Map and the assistant call it.
#include <echo/scripting/graph_starters.hpp>
#include <echo_contracts.hpp>
#include <ui/gamemode_presets.hpp>

#include <functional>
#include <optional>
#include <string>
#include <string_view>

namespace echo::script {
class GraphStore;
}

namespace echo::ui::gamemode {

struct ReadyOptions {
    std::optional<Vec3> middle;            // what the mode is placed around; empty: the middle between the goals or the teams
    bool                discard_edits{};   // as apply_preset
    bool                replace_own{};     // as apply_preset
};

// Why this mode can't be played on the open map, "" when it can. Cheap enough to ask for every tile.
std::string ready_refusal(const Preset&, std::string_view map_family);

// Refuses E_BUSY while the level its screens are copied from loads (it starts that itself): ask again in a second. Zones and screens an earlier choice placed are used again where they stand, and
// go when the new mode has no use for them. Info lines say what was left out. The placed objects end up selected.
bool ready_mode_screen_loaded(EditorController&);   // false while use_ready_mode would answer E_BUSY; starts the load
Status use_ready_mode(EditorController&, script::GraphStore*, std::string_view key, const ReadyOptions& = {});

// One change to the mode with its script built again, in one undo step. A pick that is still open leaves the script for
// later; any other reason it can't be built comes back as an Info line. A script edited by hand is never touched.
Status change_mode(EditorController&, script::GraphStore*, const std::string& label, const std::function<Status()>& change);

// "Points to win" of a mode made of parts: the number its round-ending parts share. nullopt when it has none.
std::optional<int> points_to_win(const model::mode::ModeSpec&);
// The same number on every part that counts to it, and the script built again, in one undo step.
Status set_points_to_win(EditorController&, script::GraphStore*, int points);

}  // namespace echo::ui::gamemode
