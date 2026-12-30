#pragma once
// Which map wrote an exported file, kept as one list on this PC, so an export never replaces another map's file unasked.
#include <filesystem>
#include <span>
#include <string_view>

#include <echo/foundation/primitives.hpp>

namespace echo::dist {

enum class ExportedBy : u8 {
    Nobody,       // no such file
    ThisMap,
    AnotherMap,
    Unknown,      // not listed, or changed since
};

// `project` tells maps apart: the map's own file.
ExportedBy exported_by(const std::filesystem::path& list, const std::filesystem::path& file, std::string_view project);
Status     note_exported(const std::filesystem::path& list, std::span<const std::filesystem::path> files, std::string_view project);

}  // namespace echo::dist
