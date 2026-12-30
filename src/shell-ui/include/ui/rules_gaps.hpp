#pragma once
// What stops working, without any error in the game. In a map that runs without the game's own rules script: that script
// starts the match, unlocks capture points, lets the disc score and opens the goals again. With it: a private combat match
// that nobody can start. With or without it: a match that ends and sends nobody home. Pure reads of a Document.
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <echo_contracts.hpp>

namespace echo::script { class EventRegistry; class GraphStore; }

namespace echo::ui {

class EditorController;

enum class RulesGapKind : u8 { CaptureLocked, PayloadStopped, DiscCantScore, GoalShuts, SpawnNumbers, NobodyReady, NobodyGoesHome };

struct RulesGap {
    RulesGapKind         kind{};
    std::vector<ActorId> actors;
    std::string          message;
    std::string          hint;
    std::string          fix_label;   // empty: nothing the editor can repair on its own
};

// Only NobodyReady and NobodyGoesHome while one of the game's rules scripts is in the map. A step whose name or value is
// wired in counts as the right one. `private_combat`: the map is made for private combat matches too.
std::vector<RulesGap> rules_gaps(const model::Document&, const script::GraphStore*, std::string_view map_name, const script::EventRegistry*, bool private_combat);

// The gap's repair as one undo step: a small script on the level, or the spawn points of the team numbered in order.
Status repair_rules_gap(EditorController&, RulesGapKind, std::span<const ActorId> actors);

}  // namespace echo::ui
