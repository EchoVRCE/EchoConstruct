#include <echo/foundation/work_counters.hpp>

#include <string>

extern "C" __declspec(dllimport) int __stdcall QueryThreadCycleTime(void* thread, unsigned long long* cycles);
extern "C" __declspec(dllimport) void* __stdcall GetCurrentThread();

namespace echo::perf {

namespace {
thread_local WorkCounters g_counters{};
thread_local PhaseTimes   g_phases{};
std::string               g_mutants;  // ",a,b," so a lookup of ",name," is exact
}  // namespace

WorkCounters& counters() noexcept { return g_counters; }

PhaseTimes& phase_times() noexcept { return g_phases; }

void reset_counters() noexcept {
    g_counters = {};
    g_phases   = {};
}

void set_mutants(std::string_view comma_separated) { g_mutants = "," + std::string(comma_separated) + ","; }

bool mutant(std::string_view name) noexcept {
    if (name.empty() || g_mutants.empty()) return false;
    for (std::size_t at = g_mutants.find(name); at != std::string::npos; at = g_mutants.find(name, at + 1)) {
        if (g_mutants[at - 1] == ',' && g_mutants[at + name.size()] == ',') return true;
    }
    return false;
}

std::string_view phase_name(Phase p) noexcept {
    static constexpr std::string_view names[kPhaseCount] = {
        "author_duplicate",     "own_rows_for_copies", "give_copies_own_rows", "compact_body_patches",
        "delete_actors",        "alias_repair",        "withdrawn_import_patches", "repool_patches",
        "session_apply",        "bound_rebuild_index", "validator_apply",      "validator_rebuild_all",
        "refresh_hierarchy",    "publish",
    };
    const auto i = static_cast<std::size_t>(p);
    return i < kPhaseCount ? names[i] : std::string_view{"?"};
}

u64 thread_cycles() noexcept {
    unsigned long long cycles = 0;
    QueryThreadCycleTime(GetCurrentThread(), &cycles);
    return cycles;
}

}  // namespace echo::perf
