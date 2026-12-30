// Export's "Small file for friends" and what Open does with such a file (ui/changes_file.hpp).
#pragma once

#include <filesystem>
#include <optional>

namespace echo::shell {

struct Shell;

// Off until opening files from strangers has had its safety review: no button, and Open says so. A build with
// ECHO_CHANGES_FILES defined has it.
#ifdef ECHO_CHANGES_FILES
inline constexpr bool kChangesFiles = true;
#else
inline constexpr bool kChangesFiles = false;
#endif

bool is_changes_map(const std::filesystem::path&);
// Builds the map from this PC's game in a new folder among the user's maps, behind the opening card. nullopt: it could not
// be, and the user has been told why.
std::optional<std::filesystem::path> build_changes_map(Shell&, const std::filesystem::path& file);

// Writes the open map's file beside the map, in the background.
void        start_changes_map(Shell&);
const char* why_no_changes_map(Shell&);   // greys the button and is its tooltip; nullptr: it can be written
void        draw_changes_map(Shell&);     // the wait, then how it ended
void        tick_changes_map();           // every frame

}  // namespace echo::shell
