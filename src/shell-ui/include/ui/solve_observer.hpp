#pragma once

// LIGHTING-FIT-SHIP 4.4: drives frame ticks and watches that none of them starts a lighting solve. menu_selftest
// passes the editor's real tick and lighting_fit_running; tests/lighting_autosolve_observer_main.cpp proves the
// observer itself catches a planted start. Header-only, so that test links nothing of the editor.

#include <chrono>
#include <cstdint>
#include <functional>
#include <string>

namespace echo::ui {

// "" when `ticks` ticks ran, over at least `min_wall`, solve_running stayed false before and after every one, and
// solve_serial (bumped by every start) never moved, so a solve that starts and settles inside one tick is seen too;
// otherwise the failure, naming the first tick after which a solve had run.
inline std::string observe_no_solve_on_ticks(int ticks, std::chrono::milliseconds min_wall, const std::function<void(int)>& tick,
                                             const std::function<bool()>& solve_running,
                                             const std::function<std::uint64_t()>& solve_serial) {
    if (solve_running()) return "a solve was already running before the first tick";
    const std::uint64_t serial = solve_serial();
    const auto start = std::chrono::steady_clock::now();
    int ran = 0;
    for (; ran < ticks; ++ran) {
        tick(ran);
        if (solve_running()) return "a solve started on tick " + std::to_string(ran);
        if (solve_serial() != serial) return "a solve started and settled within tick " + std::to_string(ran);
    }
    const auto wall = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start);
    if (ticks <= 0) return "no ticks ran";
    if (wall < min_wall)
        return std::to_string(ran) + " ticks took " + std::to_string(wall.count()) + " ms, under the " + std::to_string(min_wall.count()) +
               " ms the check needs";
    return {};
}

}  // namespace echo::ui
