#pragma once
// The backdrop (sky and distant scenery) a map can have, as one list and one call: New Map and the Maps window.

#include <filesystem>
#include <string>
#include <vector>

#include <ui/controller.hpp>

namespace echo::ui {

struct BackdropChoice {
    enum class Kind : u8 { None, Own, Level };
    Kind        kind{};
    std::string level;   // Kind::Level only: the game level it comes from
    std::string title;   // "No backdrop", "Its own", "Arena"
    std::string note;    // one or two plain sentences for a tooltip
};

// What a map made from `source_level` can take: no backdrop (what a blank starts with), its own, then the other game
// levels' by title. The map does not have to exist yet. Reads the game files' index, so keep the list, not per frame.
std::vector<BackdropChoice> backdrop_choices(const EditorController&, const std::filesystem::path& corpus, const std::string& source_level);

// Gives the open map that backdrop, as one undo step; none when it already has it.
Status apply_backdrop_choice(EditorController&, const BackdropChoice&);

}  // namespace echo::ui
