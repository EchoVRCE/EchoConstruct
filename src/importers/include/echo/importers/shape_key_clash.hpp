#pragma once

// T5: a map's shape ids against the levels the game loads with it. The engine
// merges every loaded level's shape lists array by array (sshapelist merge, from the cshapecs
// level attach) and stops loading on a key the destination array already holds, so a clash is a
// (shape array, map0 key) pair, never a key alone.

#include <array>
#include <filesystem>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include <echo/codecs/game_level_shapes.hpp>
#include <echo/document-model/validate.hpp>

namespace echo::importers {

using ParentOf    = std::function<std::optional<std::string>(std::string_view level)>;   // nothing for the root
using LoaderOf    = std::function<std::optional<std::string>(std::string_view level)>;   // nothing: its parent loads it
using SublevelsOf = std::function<std::vector<std::string>(std::string_view level)>;

// The levels the game holds while `level` runs under `parent`: the level that loads it when that is not its
// parent (a lobby section's main lobby) with that loader's parent chain, the parent chain up to the root, and
// the sublevels `level` and each of those load (so a lobby section's sibling sections). `level` itself is left
// out: the export replaces its stock copy, so stock content does not clash with its own source.
std::vector<std::string> co_loaded_levels(std::string_view level, std::string_view parent, const ParentOf&,
                                          const LoaderOf&, const SublevelsOf&);

struct CoLoadedShapeKeys {
    // Per shape array: map0 key -> the first listed level holding it.
    std::array<std::unordered_map<u64, std::string>, codecs::kShapeArrayCount> level_of;
    std::vector<std::string> unread;   // "<level>: <reason>" for each level whose scene could not be read
};

// The keys of `levels`, read from each one's CGSceneResource in `corpus` (its SShapeLists, the lists cshapecs
// merges). A level the corpus ships no scene for has no shapes; a missing scene folder or an unreadable
// scene is listed in `unread`.
CoLoadedShapeKeys co_loaded_shape_keys(const std::filesystem::path& corpus, std::span<const std::string> levels);

std::vector<model::ShapeKeyClash> shape_key_clashes(const codecs::ShapeSet&, const CoLoadedShapeKeys&);

}  // namespace echo::importers
