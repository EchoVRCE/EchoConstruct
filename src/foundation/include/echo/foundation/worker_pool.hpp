#pragma once

#include <chrono>
#include <thread>
#include <vector>

// One process-wide cap on worker threads, shared by every pool that runs through run_on_workers. Nested pools
// (a stage job converting textures whose encoder splits block rows) borrow helpers from the same budget, so the
// whole tree runs on at most worker_cap() threads instead of the product of each pool's size.
namespace echo {

// 0 restores the default, hardware_concurrency.
void     set_worker_cap(unsigned cap) noexcept;
unsigned worker_cap() noexcept;
// The threads a background job may keep busy: the cap less two, left to the UI and the system (>= 1).
unsigned background_workers() noexcept;

// Lowers the calling thread to below-normal priority until destroyed, so background work yields to the UI thread.
class BelowNormalPriority {
public:
    BelowNormalPriority() noexcept;
    ~BelowNormalPriority();
    BelowNormalPriority(const BelowNormalPriority&)            = delete;
    BelowNormalPriority& operator=(const BelowNormalPriority&) = delete;

private:
    int previous_;
};

// Borrows up to `wanted - 1` helper slots without waiting; count() is the caller plus the helpers it got (>= 1).
class WorkerLease {
public:
    explicit WorkerLease(unsigned wanted) noexcept;
    ~WorkerLease();
    WorkerLease(const WorkerLease&)            = delete;
    WorkerLease& operator=(const WorkerLease&) = delete;
    unsigned count() const noexcept { return helpers_ + 1; }

private:
    unsigned helpers_ = 0;
};

// Marks the calling thread as holding a lock that helper threads may also take: the frame's GPU driver lock.
// While any mark is held, run_on_workers runs on the caller alone and reports it, because joining a helper that
// waits on that lock would never return. A hold longer than marked_lock_budget is reported when it ends.
class HeldLockMark {
public:
    explicit HeldLockMark(const char* label) noexcept;
    ~HeldLockMark();
    HeldLockMark(const HeldLockMark&)            = delete;
    HeldLockMark& operator=(const HeldLockMark&) = delete;

private:
    const char*                           label_;
    std::chrono::steady_clock::time_point start_;
};

inline constexpr std::chrono::milliseconds marked_lock_budget{250};

bool     holds_marked_lock() noexcept;
unsigned marked_lock_pool_refusals() noexcept;   // run_on_workers calls this process ran alone under a mark
unsigned marked_lock_overruns() noexcept;        // outermost marked holds over the budget
// The most workers any one lease (run_on_workers call) got since reset_widest_pool: whether a pool had its helpers.
unsigned widest_pool() noexcept;
void     reset_widest_pool() noexcept;
// Where the reports go; nullptr restores stderr. Called on the thread that broke the rule.
void set_marked_lock_reporter(void (*report)(const char* message)) noexcept;
// Test seam for the must-fail run: false lets run_on_workers start helpers under a mark, as before the guard.
void enforce_marked_lock_guard(bool on) noexcept;

// Every taker of the driver lock calls before_driver_lock before it blocks. The installed check may throw to refuse
// the calling thread: the Quest compile workers install one, since a worker parked on the frame's lock stalls every
// compile queued behind it. Nothing is installed by default.
void set_driver_lock_check(void (*check)(const char* where)) noexcept;
void before_driver_lock(const char* where);

// The worker count run_on_workers may use from this thread: 1 under a marked lock.
unsigned workers_allowed_here(unsigned wanted) noexcept;

// Calls body(worker, workers) once per worker, worker 0 on the calling thread, and returns when all have finished.
template <class Body>
void run_on_workers(unsigned wanted, const Body& body) {
    const WorkerLease lease(workers_allowed_here(wanted));
    const unsigned    workers = lease.count();
    std::vector<std::jthread> helpers;
    helpers.reserve(workers - 1);
    for (unsigned w = 1; w < workers; ++w) helpers.emplace_back([&body, w, workers] { body(w, workers); });
    body(0u, workers);
}

}  // namespace echo
