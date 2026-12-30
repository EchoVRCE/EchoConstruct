#pragma once

// The engine-facing half of the D2c detours (design section 5), kept apart from the patching in
// dll_main.cpp so the host test drives exactly this code with simulated engine calls. Every original
// is called by the detour itself, outside anything that could catch the engine's own exceptions.

#include <atomic>
#include <cstdint>
#include <optional>

#include "level_session.hpp"
#include "submode_gate.hpp"
#include "log_sink.hpp"
#include "map_loader_pins.hpp"
#include "origin_log.hpp"
#include "redirect_index.hpp"

namespace echo::maploader {

class D2cHooks {
public:
    D2cHooks(LevelSession& session, ResidencyProbe& probe, std::uintptr_t image_base, LogSink log);

    // The level request, before the original: who asked for `level` (P0 section B).
    void on_level_request(std::uint64_t level, std::uintptr_t return_address) noexcept;

    // CncaGameSpace::Load, after the adds mounted and notices were flushed, before the original.
    Verdict before_load(const void* gs, std::uint64_t level);
    // After the original returned.
    void after_load(const void* gs);

    // The gamespace unload returned `rc`. Only a successful unload withdraws: a failed one keeps its level
    // loaded (P0b F14c). Then the level's origin record is dropped.
    void after_unload(const void* gs, std::uint32_t rc) noexcept;

    // CncaGameSpace::Load once the loader has disabled itself: latch the session's taint (idempotent)
    // and run the only check left (section 8.5).
    std::optional<BlockInfo> disabled_fire(std::uint64_t level) noexcept;
    // After every fire and successful unload the gate is synced to the session's play map. `maps` is
    // indexed like the session's maps.
    void set_submode_gate(submode::Gate* gate, std::span<const InstalledMap> maps) noexcept;

private:
    LevelSession&   session_;
    ResidencyProbe& probe_;
    OriginLog       origins_;
    std::uintptr_t  image_base_;
    LogSink         log_;
    submode::Gate*  gate_ = nullptr;
    std::span<const InstalledMap> maps_;

    void sync_submode() noexcept;
};

// What the detours below read. Set before HookSet::install arms them; the originals are written by
// the install. `hooks` null (never set, or the loader disabled itself) makes the request and unload
// detours plain calls to the engine; `live` is the only state the hot lookup reads.
struct D2cDetourState {
    std::atomic<D2cHooks*>               hooks{nullptr};
    const std::atomic<const LiveTable*>* live = nullptr;
    FnIndexLookup                        index_lookup = nullptr;
    FnLevelRequest                       level_request = nullptr;
    FnGsUnload                           gs_unload = nullptr;
};
extern D2cDetourState g_d2c;

// The index lookup (HOT): no lock, no allocation, no logging.
std::uint32_t __fastcall h_IndexLookup(void* rm, std::uint64_t type, std::uint64_t name, std::uint64_t a4,
                                       std::uint64_t a5, void* a6_res, std::uint64_t a7_index, void* a8_desc);
std::uint64_t __fastcall h_LevelRequest(void* world, void* req, std::uint64_t nowait);
std::uint32_t __fastcall h_GsUnload(void* gs);

}  // namespace echo::maploader
