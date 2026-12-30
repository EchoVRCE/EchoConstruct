#pragma once

// Renames rows of a package manifest (src/distribution/engine_mount.cpp has the format), for maps that add the same
// name with different bytes: a package stays merged until the game closes, so each needs a name of its own.

#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace echo::maploader {

struct OwnName {
    std::uint64_t type;
    std::uint64_t name;   // what the map's resources and the game ask for
    std::uint64_t own;    // what its package holds instead
};

// `file` is a whole manifest as the .kfclvl writer makes it (a zstd frame of raw blocks). Its size doesn't change.
// False when a row is missing or the file is not such a manifest; `why` says it and `file` is as before.
bool give_own_names(std::vector<std::uint8_t>& file, std::span<const OwnName> names, std::string& why);

}  // namespace echo::maploader
