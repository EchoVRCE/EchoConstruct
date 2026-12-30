#pragma once

#include <cstddef>
#include <string_view>

#include <echo/foundation/primitives.hpp>

// Deterministic work counters for the edit-op path (PERF_TABLES §3.3). The op-scaling test resets them before an op
// and reads them after; a semantic counter that grows from N to 4N actors marks an O(level) loop.
namespace echo::perf {

struct WorkCounters {
    // semantic: flat N->4N on class S and D
    u64 bytes_decoded, bytes_encoded, bytes_hashed, bytes_diffed;
    u64 actors_scanned, components_scanned, resources_scanned;
    u64 compactions, fallbacks;
    u64 index_rebuilds;           // DocIndex::build or the SI row set re-read outside verify mode
    u64 bound_index_rebuilds;     // Bound::rebuild_index
    u64 hierarchy_rebuilds;       // mirrors controller.hpp refresh_hierarchy
    u64 validator_rescans;        // Validator full slot passes and rebuild_all
    u64 bridge_actor_rereads;     // with_deltas per-actor reads
    u64 heir_candidates_scanned;  // rowless placements examined by the heir choice
    u64 deltas_emitted;           // SceneDeltas recorded by Bound
    // dense-shift: bounded structurally, reported
    u64 bytes_shifted;       // memmove tails in splices, field-vector moves, actor-vector moves (bytes)
    u64 slots_shifted;       // slot words written by SlotShift
    u64 words_adjusted;      // StridedAdjust words written
    u64 positions_repaired;  // DocIndex position entries rewritten after an erase or insert
    u64 records_walked;      // skip-walk over variable-length records
};

WorkCounters& counters() noexcept;  // thread_local
void          reset_counters() noexcept;

// Test-only switches: a comma-separated list set once by a test's --mutant flag.
void set_mutants(std::string_view comma_separated);
bool mutant(std::string_view name) noexcept;

// Where an op's time goes, function by function: thread cycles spent inside each phase (inclusive of nested phases).
enum class Phase : u8 {
    author_duplicate,
    own_rows_for_copies,
    give_copies_own_rows,
    compact_body_patches,
    delete_actors,
    alias_repair,
    withdrawn_import_patches,
    repool_patches,
    session_apply,
    bound_rebuild_index,
    validator_apply,
    validator_rebuild_all,
    refresh_hierarchy,
    publish,
    count_
};
inline constexpr std::size_t kPhaseCount = static_cast<std::size_t>(Phase::count_);

struct PhaseTimes {
    u64 cycles[kPhaseCount];
    u64 calls[kPhaseCount];
};

PhaseTimes&      phase_times() noexcept;  // thread_local; reset_counters() clears it too
std::string_view phase_name(Phase p) noexcept;
u64              thread_cycles() noexcept;

class PhaseScope {
public:
    explicit PhaseScope(Phase p) noexcept : phase_(p), start_(thread_cycles()) {}
    ~PhaseScope() {
        PhaseTimes& t = phase_times();
        t.cycles[static_cast<std::size_t>(phase_)] += thread_cycles() - start_;
        ++t.calls[static_cast<std::size_t>(phase_)];
    }
    PhaseScope(const PhaseScope&)            = delete;
    PhaseScope& operator=(const PhaseScope&) = delete;

private:
    Phase phase_;
    u64   start_;
};

}  // namespace echo::perf
