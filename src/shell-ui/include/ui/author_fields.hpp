#pragma once
// Who made a file and with what, taken out of a copy of it: the names, tools and comments a modelling, paint or sound
// program writes into its files. What the file shows or plays stays the same.
#include <functional>
#include <string>
#include <string_view>
#include <vector>

#include <echo/foundation/primitives.hpp>

namespace echo::ui {

// `extension` as in ".glb", any case. The file keeps its length, so nothing in it moves. False: it may still hold notes and
// can't go out. That is every type but .glb, .gltf, .png, .jpg, .jpeg, .tga, .dds, .bmp and .wav, a damaged file, and a
// model with a picture inside that is none of .png and .jpg, or is written as text.
[[nodiscard]] bool clear_author_fields(std::string_view extension, std::vector<u8>& bytes);

// The JSON of a .gltf or .glb with its escapes read and the data written as text left out; empty for any other type.
std::string gltf_words(std::string_view extension, std::vector<u8>& bytes);

// An .obj or .mtl without its comment lines. `other_file` gets each file name the text reads and answers with the name
// to write instead.
std::string clean_obj_text(std::string_view text, const std::function<std::string(std::string_view name)>& other_file);

}  // namespace echo::ui
