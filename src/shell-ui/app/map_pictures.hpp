// Small pictures of maps and game levels, for the lists they are opened from.
#pragma once

#include <filesystem>
#include <string_view>

#include <imgui.h>

namespace echo::shell {

struct Shell;

// `of` is a map, for its newest picture, or a PNG. Without a picture `icon` stands in its place. Fills `size` from `at`.
void draw_map_picture(ImDrawList*, const std::filesystem::path& of, const char* icon, ImVec2 at, ImVec2 size);

// The view as it is now, kept as the picture of the map just saved.
void keep_map_picture(Shell&);

// The same for a game level that is open and unchanged. Does nothing for anything else.
void keep_level_picture(Shell&);
std::filesystem::path level_picture_path(std::string_view level);
// The picture that comes with the editor, of a blank, a starter or a room (by template key) or of a game level. It stands
// in for a level's own picture until there is one.
std::filesystem::path start_picture_path(std::string_view key);

}  // namespace echo::shell
