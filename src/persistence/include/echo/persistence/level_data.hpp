#pragma once

#include <cstddef>
#include <filesystem>
#include <string_view>

#include <echo/document-model/carried.hpp>
#include <echo/foundation/primitives.hpp>

// A level opened from a Quest stage carries files from that stage. At save they are copied into the project's
// level_data folder (the stage's own layout, so it also serves as the data overlay's files_root), and the project
// file names them `level_data/<type>/<file>`. In memory those locators are absolute, so every `corpus / locator`
// reader resolves them unchanged.
namespace echo::persist {

inline constexpr std::string_view kLevelDataLocator = "level_data/";

// <project>.level_data, beside the project file like its other sidecars.
std::filesystem::path level_data_dir(const std::filesystem::path& project);

struct LevelDataCopy {
    std::size_t copied = 0;    // written from the stage
    std::size_t kept = 0;      // already there with the same bytes
    std::size_t removed = 0;   // in level_data but not in the stage
};

// Mirrors `stage` into level_data_dir(project). Nothing is read when `stage` already is that folder.
Result<LevelDataCopy> copy_level_data(const std::filesystem::path& stage, const std::filesystem::path& project);

// The carried set as the project file stores it: absolute locators under `stage` become level_data/<rel>.
model::CarriedSet portable_locators(const model::CarriedSet&, const std::filesystem::path& stage);

// level_data/<rel> locators become absolute under level_data_dir(project). Blocking when a file is missing or
// its size differs, so a project whose level_data was lost refuses to open instead of opening half a level.
// Returns whether any locator named level_data.
Result<bool> resolve_level_data(model::CarriedSet&, const std::filesystem::path& project);

}  // namespace echo::persist
