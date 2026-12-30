#pragma once

// Custom-named payload and capture point maps. The game picks those sub-modes by comparing the match
// level's symbol with rad_hash values kept in .rdata (one check for payload, one for capture
// point, and 9 inlined copies), and every site loads the value from the same qword. While a map whose
// manifest names a "submode" is live, the loader puts the map's level hash in one of those qwords and
// puts the stock value back when the map is no longer live. Engine thread only.

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>

#include "log_sink.hpp"

namespace echo::maploader {
struct InstalledMap;
}

namespace echo::maploader::submode {

struct Slot {
    const char*   name;
    std::uint32_t rva;
    std::uint64_t stock;
};
// No stock level is named pty_mpl_combat_pebbles, so this payload qword is free.
inline constexpr Slot kPayload{"payload level", 0x16DFFC0u, 0xEA49CDE332AA536Full};
// Capture point has no free qword. Combustion's own is safe: stock combustion cannot be live while
// the custom map is, and the stock value is back before any other level plays.
inline constexpr Slot kCapturePoint{"capture point level", 0x16DFFE8u,
                                    0x42670F2BED45703Cull};

const Slot* slot_for(std::string_view submode) noexcept;

struct Want {
    std::string   map;   // file name, for the log
    std::string   submode;
    std::uint64_t level_hash{};
};
// Null unless the map's manifest names a sub-mode.
std::optional<Want> want_of(const InstalledMap& map);
// The gate syncs on the level-scoped hooks' fires, so a sub-mode map needs them armed even when no map
// redirects anything. Unmarked, a payload map crashes the game the moment play starts.
bool needs_level_hooks(std::span<const InstalledMap> maps, bool any_redirects);

// Puts `value` in the 8 bytes at `at`, which may sit in a read-only page. False with a sentence in
// `error`, and then nothing was written. `warning` gets a sentence when the write stands but the page
// stays writable.
using WriteQword = bool (*)(std::uintptr_t at, std::uint64_t value, std::string& error, std::string& warning);
// engine_limits' all-or-nothing VirtualProtect write.
bool pinned_write(std::uintptr_t at, std::uint64_t value, std::string& error, std::string& warning);

class Gate {
public:
    Gate(std::uintptr_t image_base, LogSink log, WriteQword write = &pinned_write);
    // Makes the slots match `want` (null: no sub-mode map is live): the slot armed for any other map
    // is restored first. Idempotent, so every level fire and unload can call it.
    void sync(const std::optional<Want>& want);
    bool armed() const noexcept { return armed_.has_value(); }

private:
    struct Armed {
        const Slot*   slot;
        std::uint64_t value;
        std::string   map;
        std::string   submode;
    };
    std::uint64_t read(const Slot& slot) const noexcept;
    void          arm(const Want& want, const Slot& slot);
    bool          restore();

    std::uintptr_t       base_;
    LogSink              log_;
    WriteQword           write_;
    std::optional<Armed> armed_;
};

}  // namespace echo::maploader::submode
