#include "package_names.hpp"

#include <cstddef>
#include <cstring>
#include <map>
#include <utility>

namespace echo::maploader {
namespace {

constexpr std::size_t   kFileHeader = 24;
constexpr std::uint32_t kZstdMagic = 0xFD2FB528;
constexpr std::size_t   kTableHeader = 192;   // the resource and extra tables' row counts lie at +56 and +120
constexpr std::size_t   kResourceRow = 32;
constexpr std::size_t   kExtraRow = 40;       // starts with the resource row's type and name

template <class T>
T read(std::span<const std::uint8_t> bytes, std::size_t at) {
    T value;
    std::memcpy(&value, bytes.data() + at, sizeof value);
    return value;
}

struct Block {
    std::size_t at;
    std::size_t size;
};

// The raw blocks of the frame that fills the rest of the file; empty when it is anything else.
std::vector<Block> raw_blocks(std::span<const std::uint8_t> file) {
    std::size_t at = kFileHeader;
    if (file.size() < at + 14 || std::memcmp(file.data(), "ZSTD", 4) != 0 || read<std::uint32_t>(file, at) != kZstdMagic) return {};
    const std::uint8_t descriptor = file[at + 4];
    if (descriptor != 0x80 && descriptor != 0xC0) return {};
    at += 6 + (descriptor == 0xC0 ? 8 : 4);

    std::vector<Block> blocks;
    for (bool last = false; !last;) {
        if (file.size() - at < 3) return {};
        const std::uint32_t header = file[at] | std::uint32_t{file[at + 1]} << 8 | std::uint32_t{file[at + 2]} << 16;
        const std::size_t   size = header >> 3;
        at += 3;
        if ((header >> 1 & 3) != 0 || file.size() - at < size) return {};
        blocks.push_back({at, size});
        at += size;
        last = (header & 1) != 0;
    }
    return at == file.size() ? blocks : std::vector<Block>{};
}

}  // namespace

bool give_own_names(std::vector<std::uint8_t>& file, std::span<const OwnName> names, std::string& why) {
    const std::vector<Block>  blocks = raw_blocks(file);
    std::vector<std::uint8_t> tables;
    for (const Block& b : blocks) {
        const auto from = file.begin() + static_cast<std::ptrdiff_t>(b.at);
        tables.insert(tables.end(), from, from + static_cast<std::ptrdiff_t>(b.size));
    }
    const std::uint64_t rows = tables.size() < kTableHeader ? 0 : read<std::uint64_t>(tables, 56);
    if (rows == 0 || rows != read<std::uint64_t>(tables, 120) || rows > (tables.size() - kTableHeader) / (kResourceRow + kExtraRow)) {
        why = "its package manifest is not one this loader can rename in";
        return false;
    }

    std::map<std::pair<std::uint64_t, std::uint64_t>, std::uint64_t> own;
    for (const OwnName& n : names) own.emplace(std::pair{n.type, n.name}, n.own);
    std::size_t renamed = 0;
    for (std::size_t r = 0; r < rows; ++r) {
        const std::size_t at = kTableHeader + r * kResourceRow;
        const std::size_t extra = kTableHeader + rows * kResourceRow + r * kExtraRow;
        const auto        it = own.find({read<std::uint64_t>(tables, at), read<std::uint64_t>(tables, at + 8)});
        if (it == own.end()) continue;
        if (std::memcmp(&tables[at], &tables[extra], 16) != 0) {
            why = "its package manifest names a resource in two ways";
            return false;
        }
        std::memcpy(&tables[at + 8], &it->second, 8);
        std::memcpy(&tables[extra + 8], &it->second, 8);
        ++renamed;
    }
    if (renamed != own.size()) {
        why = "its package manifest lacks a resource that manifest.json lists";
        return false;
    }

    std::size_t from = 0;
    for (const Block& b : blocks) {
        std::memcpy(file.data() + b.at, tables.data() + from, b.size);
        from += b.size;
    }
    return true;
}

}  // namespace echo::maploader
