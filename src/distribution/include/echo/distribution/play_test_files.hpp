#pragma once
// Play's test map in the game's maps folder: what it is called, and the list beside it that proves a file is ours. Shared
// by the editor, which puts it in and takes it out again, and EchoConstructTestStart.dll, which takes out one that a
// crash left behind.

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace echo::dist {

// The loader only takes a file that is called like the map inside it, and of two maps for one level the one that sorts
// first. "a0" is the first a valid map name can begin with that people don't use. Short, because the loaders before 1.0.0
// put the name into a path that Windows limits to 259 characters.
inline constexpr std::string_view kPlayTestPrefix = "a0_ec_play_";
// Such files may still lie there.
inline constexpr std::string_view kPlayTestPrefixUntil102 = "a0_echoconstruct_play_";
inline constexpr std::string_view kPlayTestPrefixUntil13b = "000-echoconstruct-play-";
inline constexpr std::wstring_view kPlayTestList = L"play_by_echoconstruct.tsv";

constexpr bool is_play_test_name(std::string_view file) noexcept {
    return (file.starts_with(kPlayTestPrefix) || file.starts_with(kPlayTestPrefixUntil102) || file.starts_with(kPlayTestPrefixUntil13b)) &&
           file.find_first_of("/\\:") == std::string_view::npos;
}

// A row of the list: name, size and FNV-1a of the content, with tabs between.
inline constexpr std::uint64_t kRowHashStart = 0xcbf29ce484222325ull;

inline std::uint64_t row_hash(const void* bytes, std::size_t size, std::uint64_t hash = kRowHashStart) noexcept {
    const auto* at = static_cast<const std::uint8_t*>(bytes);
    for (const auto* end = at + size; at != end; ++at) hash = (hash ^ *at) * 0x100000001b3ull;
    return hash;
}

inline std::string file_row(std::string_view name, std::uint64_t size, std::uint64_t hash) {
    return std::string(name) + "\t" + std::to_string(size) + "\t" + std::to_string(hash);
}

}  // namespace echo::dist
