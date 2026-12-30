#pragma once

// Who asked for a level. h_LevelRequest records the caller's return address before the
// original creates the load job, so the record always precedes that level's h_LevelLoad fire;
// h_LevelLoad takes it. Cold: an SRW lock and a fixed array, no allocation.

#include <array>
#include <cstddef>
#include <cstdint>
#include <utility>

#include <windows.h>

#include "log_sink.hpp"

namespace echo::maploader {

enum class Origin : std::uint8_t { Api, Parent, StateMask, NetGame, Untraced, None };

struct OriginSite {
    std::uint32_t return_rva;   // the instruction after the call into the level-request funnel
    Origin        origin;
};

// Parent = the level load loading a level's parent; StateMask = a script-enqueued sub-level; NetGame =
// the network session; Untraced = callers whose purpose is not settled, treated exactly like Api. The Api site is
// a direct call; the others call through the world's vtable slot kWorldLevelRequestSlot.
inline constexpr std::array<OriginSite, 6> kOriginSites{{
    {0x100660u, Origin::Api},
    {0x4FE454u, Origin::Parent},
    {0x4FD533u, Origin::StateMask},
    {0x1B8C6Du, Origin::NetGame},
    {0x4EAAE2u, Origin::Untraced},
    {0x50B168u, Origin::Untraced},
}};
inline constexpr std::uint32_t kRvaLevelRequestTarget = 0x4EAC60u;   // = kRvaLevelRequest
inline constexpr std::uint32_t kRvaWorldLevelRequestSlot = 0x171E600u;   // holds kRvaLevelRequestTarget
inline constexpr std::uint32_t kWorldLevelRequestSlot = 0x338;

// A return address outside kOriginSites is Untraced; None is only what take() returns without a record.
Origin origin_of(std::uintptr_t return_address, std::uintptr_t image_base) noexcept;

class OriginLog {
public:
    static constexpr std::size_t kCapacity = 64;

    OriginLog() = default;
    explicit OriginLog(LogSink log) : log_(std::move(log)) {}

    // A newer request for a hash replaces an older record; if the older one was unconsumed and had a
    // different origin the implementation logs loader.origin.replaced.
    void record(std::uint64_t level, Origin origin) noexcept;

    // At the level's fire. Returns the record only if it was made after this hash's previous fire,
    // else None: a request that was coalesced or cancelled (no fire of its own) must not colour a
    // later load of the same hash. Marks the fire.
    Origin take(std::uint64_t level) noexcept;

    // When a gamespace that loaded `level` unloads (h_GsUnload, after the original returned 0; the
    // hash comes from LevelSession::on_unload). Forgets the hash's record and its fire mark (N3).
    void drop(std::uint64_t level) noexcept;

private:
    // The layout below is P1b's to change; only the public members are the contract.
    struct Entry {
        std::uint64_t level{};
        std::uint64_t record_seq{};   // 0 = no record
        std::uint64_t fire_seq{};     // 0 = no fire since the last drop
        Origin        origin{Origin::None};
    };
    SRWLOCK                          lock_ = SRWLOCK_INIT;
    std::array<Entry, kCapacity>     entries_{};
    std::uint64_t                    seq_ = 0;
    LogSink                          log_;

    Entry* find(std::uint64_t level) noexcept;
    Entry& find_or_claim(std::uint64_t level) noexcept;
};

}  // namespace echo::maploader
