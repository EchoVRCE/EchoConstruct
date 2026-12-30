#pragma once

// Where a script DLL holds a level's name hash, and the change that points it at another level. The editor
// (script_rekey) and the map loader both use this, so the loader's copy of a game script is the editor's byte for byte.
// Standard library only: the map loader builds outside the module graph and includes this header by path.

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <span>
#include <utility>
#include <vector>

namespace echo::level_hash {

struct RawRange {
    std::size_t begin{}, end{};
};

struct Sites {
    std::vector<std::size_t> immediates;   // file offsets of the 8 immediate bytes of a `mov r64, imm64` in code
    std::vector<std::size_t> elsewhere;
};

struct Change {
    std::uint64_t from{}, to{};
};

template <class T>
T read_le(std::span<const std::uint8_t> bytes, std::size_t at) {
    T v{};
    std::memcpy(&v, bytes.data() + at, sizeof v);
    return v;
}

// The raw-data ranges of the image's executable sections. Returns what is wrong with the image, or null.
inline const char* executable_ranges(std::span<const std::uint8_t> pe, std::vector<RawRange>& out) {
    constexpr std::uint32_t kExecute = 0x20000000u;   // IMAGE_SCN_MEM_EXECUTE
    if (pe.size() < 0x40 || pe[0] != 'M' || pe[1] != 'Z') return "no MZ header";
    const auto nt = read_le<std::uint32_t>(pe, 0x3C);
    if (std::uint64_t{nt} + 24 > pe.size() || std::memcmp(pe.data() + nt, "PE\0\0", 4) != 0) return "no PE signature";
    const auto sections = read_le<std::uint16_t>(pe, std::size_t{nt} + 6);
    const auto optional_size = read_le<std::uint16_t>(pe, std::size_t{nt} + 20);
    const std::size_t table = std::size_t{nt} + 24 + optional_size;
    if (table + std::size_t{sections} * 40 > pe.size()) return "the section table runs past the file";
    for (std::size_t i = 0; i < sections; ++i) {
        const std::size_t s = table + i * 40;
        const std::size_t raw_size = read_le<std::uint32_t>(pe, s + 16);
        const std::size_t raw_pointer = read_le<std::uint32_t>(pe, s + 20);
        if (raw_pointer + raw_size > pe.size()) return "a section's raw data runs past the file";
        if ((read_le<std::uint32_t>(pe, s + 36) & kExecute) != 0 && raw_size != 0) out.push_back({raw_pointer, raw_pointer + raw_size});
    }
    return nullptr;
}

// REX.W (0x48, or 0x49 for r8-r15) then B8+r: `mov r64, imm64`, whose immediate is the 8 bytes after.
inline bool is_mov_imm64(std::span<const std::uint8_t> pe, std::size_t imm) {
    return imm >= 2 && (pe[imm - 2] == 0x48 || pe[imm - 2] == 0x49) && pe[imm - 1] >= 0xB8 && pe[imm - 1] <= 0xBF;
}

inline Sites find_sites(std::span<const std::uint8_t> pe, std::span<const RawRange> code, std::uint64_t level) {
    std::uint8_t needle[8];
    std::memcpy(needle, &level, sizeof needle);
    Sites sites;
    for (auto at = std::search(pe.begin(), pe.end(), std::begin(needle), std::end(needle)); at != pe.end();
         at = std::search(at + 1, pe.end(), std::begin(needle), std::end(needle))) {
        const std::size_t offset = static_cast<std::size_t>(at - pe.begin());
        const bool in_code = std::any_of(code.begin(), code.end(),
                                         [&](const RawRange& r) { return offset >= r.begin && offset + 8 <= r.end; });
        (in_code && is_mov_imm64(pe, offset) ? sites.immediates : sites.elsewhere).push_back(offset);
    }
    return sites;
}

// Writes `to` over every immediate holding `from`. All sites are found before the first write, so one change never
// sees another's result. Returns why the image can't be changed (it is then untouched), or null.
inline const char* point_at_levels(std::vector<std::uint8_t>& pe, std::span<const Change> changes) {
    std::vector<RawRange> code;
    if (const char* damaged = executable_ranges(pe, code)) return damaged;
    std::vector<std::pair<std::size_t, std::uint64_t>> writes;
    for (const Change& c : changes) {
        const Sites sites = find_sites(pe, code, c.from);
        if (!sites.elsewhere.empty()) return "it holds the level's name in a form that can't be changed";
        if (sites.immediates.empty()) return "it doesn't name the level";
        for (std::size_t at : sites.immediates) writes.emplace_back(at, c.to);
    }
    for (const auto& [at, to] : writes) std::memcpy(pe.data() + at, &to, sizeof to);
    return nullptr;
}

}  // namespace echo::level_hash
