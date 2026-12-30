#include <echo/distribution/exported_files.hpp>

#include <fstream>
#include <optional>
#include <string>

namespace echo::dist {
namespace {

namespace fs = std::filesystem;

// A row is <path> <size> <time of the last change> <project>; the last row of a path counts.
std::string path_key(const fs::path& file) { return echo::path_utf8(file.lexically_normal()) + "\t"; }

std::optional<std::string> stamp(const fs::path& file) {
    std::error_code size_error, time_error;
    const auto      size = fs::file_size(file, size_error);
    const auto      time = fs::last_write_time(file, time_error);
    if (size_error || time_error) return std::nullopt;
    return std::to_string(size) + "\t" + std::to_string(time.time_since_epoch().count()) + "\t";
}

}  // namespace

ExportedBy exported_by(const fs::path& list, const fs::path& file, std::string_view project) {
    std::error_code ec;
    if (fs::symlink_status(file, ec).type() == fs::file_type::not_found) return ExportedBy::Nobody;
    const std::string key = path_key(file);
    std::string       last;
    std::ifstream     in(list, std::ios::binary);
    for (std::string row; std::getline(in, row);)
        if (row.starts_with(key)) last = row.substr(key.size());
    const std::optional<std::string> now = stamp(file);
    if (!now || !last.starts_with(*now)) return ExportedBy::Unknown;
    return std::string_view(last).substr(now->size()) == project ? ExportedBy::ThisMap : ExportedBy::AnotherMap;
}

Status note_exported(const fs::path& list, std::span<const fs::path> files, std::string_view project) {
    std::ofstream out(list, std::ios::binary | std::ios::app);
    for (const fs::path& file : files)
        if (const std::optional<std::string> now = stamp(file)) out << path_key(file) << *now << project << '\n';
    out.close();
    if (out) return {};
    return Status(std::vector{Diagnostic{Severity::Warning, "EXPORT.LIST", "The list of exported files could not be saved, so the next export may ask before it replaces this one.",
                                         echo::path_utf8(list), {}}});
}

}  // namespace echo::dist
