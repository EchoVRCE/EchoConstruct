#pragma once

#include <chrono>
#include <cstdint>
#include <vector>

#include "alloc_counter.hpp"

namespace echo::shell {

struct StageSample {
    const char* name;
    double      ms;
    std::uint64_t allocations;   // 0 unless alloc_count_begin() runs
};

// Off unless a bench turns it on; the bench clears the samples every frame, so they never pile up.
inline bool& stage_timing_enabled() {
    static bool enabled = false;
    return enabled;
}

inline std::vector<StageSample>& stage_samples() {
    static std::vector<StageSample> samples;
    return samples;
}

struct StageTimer {
    const char*                           name;
    bool                                  on = stage_timing_enabled();
    std::chrono::steady_clock::time_point start = on ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    std::uint64_t                         allocations = on ? alloc_count_peek() : 0;
    ~StageTimer() {
        if (!on) return;
        stage_samples().push_back({name, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count(),
                                   alloc_count_peek() - allocations});
    }
};

}  // namespace echo::shell
