#include "left_over.hpp"

#include <fstream>
#include <optional>
#include <string>
#include <vector>

#include <echo/distribution/play_test_files.hpp>

namespace echo::maploader {

namespace fs = std::filesystem;

namespace {

std::optional<std::string> row_of(const fs::path& file, std::string_view name) {
    std::ifstream     in(file, std::ios::binary);
    std::vector<char> block(1 << 20);
    std::uint64_t     size = 0, hash = dist::kRowHashStart;
    if (!in) return std::nullopt;
    while (in.read(block.data(), static_cast<std::streamsize>(block.size())) || in.gcount() > 0) {
        const auto got = static_cast<std::size_t>(in.gcount());
        size += got;
        hash = dist::row_hash(block.data(), got, hash);
    }
    return dist::file_row(name, size, hash);
}

}  // namespace

LeftOver take_left_over_test_out(const fs::path& maps_dir) {
    LeftOver      result = LeftOver::None;
    std::ifstream list(maps_dir / dist::kPlayTestList, std::ios::binary);
    for (std::string row; std::getline(list, row);) {
        const std::string name = row.substr(0, row.find('\t'));
        if (!dist::is_play_test_name(name)) continue;
        const fs::path  file = maps_dir / fs::path(std::u8string(name.begin(), name.end()));
        std::error_code ec;
        if (!fs::is_regular_file(fs::symlink_status(file, ec))) continue;
        const std::optional<std::string> there = row_of(file, name);
        if (there && *there != row) continue;
        if (there && fs::remove(file, ec)) {
            if (result == LeftOver::None) result = LeftOver::TakenOut;
        } else {
            result = LeftOver::Stuck;
        }
    }
    return result;
}

}  // namespace echo::maploader
