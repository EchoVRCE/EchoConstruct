#pragma once

// The override redirect (D2c section 6). Every installed map with override rows gets one MapRedirects, built
// in start() and never freed. Each distinct live combination of maps gets one immutable LiveTable that
// merges their rows, built on a cold path, published through one atomic pointer and never freed (a
// hook may still hold an old one). The hot path is redirected_lookup: with no live combination it is
// one acquire load and a tail call; it never logs, allocates, locks, throws, or calls anything that
// takes the resource manager lock (R+80).

#include <array>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <type_traits>
#include <vector>

#include <echo/distribution/kfclvl_format.hpp>

#include "log_sink.hpp"
#include "map_loader_pins.hpp"

namespace echo::maploader {

struct OverrideRow {
    std::uint64_t                 type;
    std::uint64_t                 name;    // stock key
    std::uint64_t                 alias;   // adds row served instead
    std::array<std::uint8_t, 32>  sha;     // sha256 of the alias row's bytes (the conflict predicate)
};
static_assert(sizeof(OverrideRow) == 56 && std::is_trivially_copyable_v<OverrideRow>);

using ConfigSwap = kfclvl::format2::ConfigRedirect;

inline constexpr std::uint32_t kMaxLiveProbe = 32;    // a build over this refuses the lower-precedence map
inline constexpr std::size_t   kMaxLiveSwaps = kfclvl::format2::kMaxConfigRedirects;
inline constexpr std::uint64_t kSlotHashMultiplier = 0x9E3779B97F4A7C15ull;

// Open addressing, linear probing: slot index = slot_hash(type, name) & (slot_count - 1).
constexpr std::uint64_t slot_hash(std::uint64_t type, std::uint64_t name) noexcept {
    const std::uint64_t h = name ^ (type * kSlotHashMultiplier);
    return h ^ (h >> 29);
}
constexpr std::size_t slot_count(std::size_t rows) noexcept { return rows == 0 ? 0 : std::bit_ceil(rows * 2); }

class MapRedirects {
public:
    MapRedirects(std::size_t map, std::vector<OverrideRow> rows, std::vector<ConfigSwap> swaps);

    std::size_t                  map() const noexcept { return map_; }
    std::span<const OverrideRow> rows() const noexcept { return rows_; }
    std::span<const ConfigSwap>  swaps() const noexcept { return swaps_; }

    // One byte per row, set by LiveTable::redirect the first time the row is served.
    std::atomic<std::uint8_t>& served(std::uint32_t row) noexcept { return served_[row]; }
    bool any_served() const noexcept;                   // cold
    bool clear_if_served(std::uint32_t row) noexcept;   // cold: exchange(0), true if it was set

private:
    std::size_t                                  map_;
    std::vector<OverrideRow>                     rows_;
    std::vector<ConfigSwap>                      swaps_;
    std::unique_ptr<std::atomic<std::uint8_t>[]> served_;
};

class LiveTable {
public:
    // `precedence`: the live play map, then Load-scoped replacements by ascending level hash, then
    // Process-scoped ones by pick order. The first writer of a (type, name) wins and every overlap is
    // logged once (loader.live.overlap <key> <winner> over <loser>). A map that would push max_probe
    // past kMaxLiveProbe, or the swaps past kMaxLiveSwaps, is left out of this table (logged).
    static std::unique_ptr<LiveTable> build(std::span<MapRedirects* const> precedence, const LogSink& log);

    // HOT. The alias for (type, name), or 0. On a hit, marks the owning map's row served
    // (relaxed load, then a relaxed store only the first time).
    std::uint64_t redirect(std::uint64_t type, std::uint64_t name) const noexcept;
    // HOT (P5L). The alias for a JsonConfig key, or 0.
    std::uint64_t config_alias(std::uint64_t key) const noexcept;
    std::uint32_t max_probe() const noexcept { return max_probe_; }

private:
    struct Slot {
        std::uint64_t              type;
        std::uint64_t              name;
        std::uint64_t              alias;    // 0 = empty slot
        std::atomic<std::uint8_t>* served;   // the owning MapRedirects' byte for this row
    };
    static_assert(sizeof(Slot) == 32, "two slots per cache line");

    std::vector<Slot>                     slots_;
    std::uint64_t                         mask_ = 0;
    std::uint32_t                         max_probe_ = 0;
    std::array<ConfigSwap, kMaxLiveSwaps> swaps_{};
    std::uint32_t                         nswaps_ = 0;
};

// The FA1FE0 detour body: `if (t = live.load(acquire)) if (a = t->redirect(type, name)) name = a;`
// then the original with every other argument untouched.
std::uint32_t redirected_lookup(const std::atomic<const LiveTable*>& live, FnIndexLookup original, void* rm,
                                std::uint64_t type, std::uint64_t name, std::uint64_t a4, std::uint64_t a5,
                                void* a6, std::uint64_t a7, void* a8) noexcept;

}  // namespace echo::maploader
