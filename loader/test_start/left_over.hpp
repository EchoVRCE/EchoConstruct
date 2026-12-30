#pragma once

#include <filesystem>

namespace echo::maploader {

enum class LeftOver { None, TakenOut, Stuck };

// Deletes the test maps that an interrupted Play left in the game's maps folder: only files that the editor's list there
// names, with the size and the content it names. The list stays for the editor. Stuck: one couldn't be deleted.
LeftOver take_left_over_test_out(const std::filesystem::path& maps_dir);

}  // namespace echo::maploader
