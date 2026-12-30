#pragma once

// The real ResidencyProbe (P2a), over the pinned build: FA3410 for the resident map, a linear scan of
// R's rows when the table is dirty, the JsonConfig registry lookup, and GetModuleHandleW for scripts.
// Every pointer it reads comes from map_loader_pins.hpp and was verified by kD2cGuards before any hook
// was armed.

#include <cstdint>
#include <string>
#include <vector>

#include "level_session.hpp"
#include "log_sink.hpp"
#include "map_loader_pins.hpp"

namespace echo::maploader {

// A barrier that has not returned after this long logs loader.probe.stall once (P0b L2), then keeps
// waiting: a stall is a finding for the rung, not a reason to skip the barrier.
inline constexpr std::uint32_t kBarrierWatchdogMs = 5000;

class EngineProbe final : public ResidencyProbe {
public:
    // `json_find` is the JsonConfig lookup's trampoline when P5L hooked it, else the function itself.
    EngineProbe(std::uintptr_t image_base, FnIsResident is_resident, FnJsonConfigFind json_find, LogSink log,
                std::uint32_t watchdog_ms = kBarrierWatchdogMs);

    void        barrier() override;
    Residency   resource(const OverrideRow& row) override;   // R null -> Unknown
    const void* json_entry(std::uint64_t key) override;
    Residency   module(const std::wstring& cache_path) override;
    Residency   program(std::uint64_t script) override;

    // Linear scans of a dirty table so far; at most one per barrier() (design section 8.3).
    std::uint64_t dirty_scans() const noexcept { return dirty_scans_; }

private:
    std::uintptr_t   image_base_;
    FnIsResident     is_resident_;
    FnJsonConfigFind json_find_;
    LogSink          log_;
    std::uint32_t    watchdog_ms_;
    bool             stall_logged_ = false;
    bool             dirty_names_taken_ = false;
    std::vector<std::uint64_t> dirty_names_;   // sorted names of the live rows, taken once per fire
    std::uint64_t    dirty_scans_ = 0;

    std::uint8_t* resource_manager() const noexcept;
    void          take_dirty_names(std::uint8_t* rm);
};

}  // namespace echo::maploader
