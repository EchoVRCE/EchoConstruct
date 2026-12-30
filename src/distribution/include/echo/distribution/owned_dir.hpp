#pragma once

// Folders the editor makes for its own files, and the only folders it ever removes whole. Making one
// writes an owner marker inside it; removing one refuses, deleting nothing, unless that marker is there.
// A folder the user picked, or one that only happens to share a name with the editor's, is never wiped.

#include <filesystem>

#include <echo/foundation/primitives.hpp>

namespace echo::dist {

inline constexpr const wchar_t* kOwnerMarkerName = L"echoconstruct.owner";

std::filesystem::path owner_marker(const std::filesystem::path& dir);
bool                  is_owned_dir(const std::filesystem::path& dir);

// Creates `dir` (absent or empty) and marks it as the editor's. A folder that already holds anything
// and carries no marker is refused (SETUP.DIR_FOREIGN) and left as it is.
Status make_owned_dir(const std::filesystem::path& dir);

// Removes `dir` and everything in it, only if it carries the marker. No folder is fine; a folder
// without the marker is refused (SETUP.DIR_FOREIGN) with nothing deleted.
Status remove_owned_dir(const std::filesystem::path& dir);

}  // namespace echo::dist
