#include "engine_probe.hpp"

#include "../script-host/host.hpp"

#include <algorithm>
#include <cstring>
#include <utility>

#include <windows.h>

namespace echo::maploader {

namespace {

SRWLOCK* rm_lock(std::uint8_t* rm) noexcept { return reinterpret_cast<SRWLOCK*>(rm + kRmLockOffset); }

template <class T>
T read_field(const std::uint8_t* at) noexcept {
    T value;
    std::memcpy(&value, at, sizeof value);
    return value;
}

}  // namespace

EngineProbe::EngineProbe(std::uintptr_t image_base, FnIsResident is_resident, FnJsonConfigFind json_find, LogSink log,
                         std::uint32_t watchdog_ms)
    : image_base_(image_base), is_resident_(is_resident), json_find_(json_find), log_(std::move(log)),
      watchdog_ms_(watchdog_ms) {}

std::uint8_t* EngineProbe::resource_manager() const noexcept {
    return *reinterpret_cast<std::uint8_t* const volatile*>(image_base_ + kRvaResourceManager);
}

void EngineProbe::barrier() {
    dirty_names_taken_ = false;
    dirty_names_.clear();
#ifndef EMK2_MUTANT_NO_BARRIER
    std::uint8_t* rm = resource_manager();
    if (rm == nullptr) return;   // no resource manager: nothing can hold its lock
    SRWLOCK* lock = rm_lock(rm);
    // SRW locks have no timed acquire: poll up to the watchdog, then log once and block.
    const ULONGLONG deadline = GetTickCount64() + watchdog_ms_;
    bool acquired = TryAcquireSRWLockShared(lock) != 0;
    while (!acquired && GetTickCount64() < deadline) {
        Sleep(1);
        acquired = TryAcquireSRWLockShared(lock) != 0;
    }
    if (!acquired) {
        if (!stall_logged_ && log_) {
            stall_logged_ = true;
            log_("loader.probe.stall the resource manager lock was not free after " + std::to_string(watchdog_ms_) +
                 " ms; still waiting");
        }
        AcquireSRWLockShared(lock);
    }
    ReleaseSRWLockShared(lock);
#endif
}

Residency EngineProbe::resource(const OverrideRow& row) {
    std::uint8_t* rm = resource_manager();
    if (rm == nullptr) return Residency::Unknown;
    const ResKey key{row.type, row.name};
    if (is_resident_(&key) != 0) return Residency::Resident;

#ifndef EMK2_MUTANT_NO_DIRTY_SCAN
    // FA3410 binary-searches without sorting first (P0 F3d), so right after an insert it can miss a
    // resident row. The fallback matches by name only: a same-named row of another class also answers,
    // which can only turn a release into a (conservative) block.
#ifdef EMK2_MUTANT_SCAN_PER_ROW
    dirty_names_taken_ = false;
    dirty_names_.clear();
#endif
    if (!dirty_names_taken_) take_dirty_names(rm);
    return std::binary_search(dirty_names_.begin(), dirty_names_.end(), row.name) ? Residency::Resident
                                                                                    : Residency::Released;
#else
    return Residency::Released;
#endif
}

// One scan per fire (section 8.3): barrier() has waited out every insert that could carry a withdrawn
// map's bytes, so a snapshot taken after it misses none of them. A clean table is re-checked on the
// next miss, since it may turn dirty before the sweep ends.
void EngineProbe::take_dirty_names(std::uint8_t* rm) {
    SRWLOCK* lock = rm_lock(rm);
    AcquireSRWLockShared(lock);
    if ((rm[kRmDirtyOffset] & 1) != 0) {
        const auto* rows = read_field<const std::uint8_t*>(rm + kRmRowsOffset);
        const auto  count = read_field<std::uint64_t>(rm + kRmRowCountOffset);
        if (rows != nullptr) dirty_names_.reserve(static_cast<std::size_t>(count));
        for (std::uint64_t i = 0; rows != nullptr && i < count; ++i) {
            const std::uint8_t* r = rows + i * kRmRowStride;
            if (read_field<const void*>(r + 16) != nullptr) dirty_names_.push_back(read_field<std::uint64_t>(r + 8));
        }
        dirty_names_taken_ = true;
        ++dirty_scans_;
    }
    ReleaseSRWLockShared(lock);
    std::sort(dirty_names_.begin(), dirty_names_.end());
}

const void* EngineProbe::json_entry(std::uint64_t key) { return json_find_(key); }

Residency EngineProbe::module(const std::wstring& cache_path) {
    return GetModuleHandleW(cache_path.c_str()) != nullptr ? Residency::Resident : Residency::Released;
}

Residency EngineProbe::program(std::uint64_t script) {
    return script_host::in_use(script) ? Residency::Resident : Residency::Released;
}

}  // namespace echo::maploader
