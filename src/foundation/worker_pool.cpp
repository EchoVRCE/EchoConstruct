#include <echo/foundation/worker_pool.hpp>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <string>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

namespace echo {

namespace {
std::atomic<unsigned> g_cap{0};
std::atomic<unsigned> g_helpers_out{0};

std::atomic<unsigned> g_pool_refusals{0};
std::atomic<unsigned> g_overruns{0};
std::atomic<unsigned> g_widest{0};
std::atomic<bool>     g_guard_on{true};
std::atomic<void (*)(const char*)> g_reporter{nullptr};
std::atomic<void (*)(const char*)> g_driver_lock_check{nullptr};
thread_local unsigned t_marks = 0;

void report(const std::string& message) {
    if (void (*sink)(const char*) = g_reporter.load()) sink(message.c_str());
    else std::fprintf(stderr, "%s\n", message.c_str());
}
}  // namespace

HeldLockMark::HeldLockMark(const char* label) noexcept : label_(label), start_(std::chrono::steady_clock::now()) { ++t_marks; }

HeldLockMark::~HeldLockMark() {
    --t_marks;
    if (t_marks != 0) return;
    const auto held = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start_);
    if (held <= marked_lock_budget) return;
    g_overruns.fetch_add(1);
    try {
        report(std::string("lock guard: ") + label_ + " held the driver lock for " + std::to_string(held.count()) + " ms (budget "
               + std::to_string(marked_lock_budget.count()) + " ms); heavy work belongs on a background job");
    } catch (...) {
    }
}

bool     holds_marked_lock() noexcept { return t_marks != 0; }
unsigned marked_lock_pool_refusals() noexcept { return g_pool_refusals.load(); }
unsigned marked_lock_overruns() noexcept { return g_overruns.load(); }
unsigned widest_pool() noexcept { return g_widest.load(); }
void     reset_widest_pool() noexcept { g_widest = 0; }
void     set_marked_lock_reporter(void (*sink)(const char*)) noexcept { g_reporter = sink; }
void     enforce_marked_lock_guard(bool on) noexcept { g_guard_on = on; }
void     set_driver_lock_check(void (*check)(const char*)) noexcept { g_driver_lock_check = check; }

void before_driver_lock(const char* where) {
    if (void (*check)(const char*) = g_driver_lock_check.load()) check(where);
}

unsigned workers_allowed_here(unsigned wanted) noexcept {
    if (wanted <= 1 || t_marks == 0 || !g_guard_on.load()) return wanted;
    g_pool_refusals.fetch_add(1);
    try {
        report("lock guard: a worker pool of " + std::to_string(wanted) + " was asked for under the driver lock; it runs on this thread "
               "alone (helpers waiting on the lock would never be joined)");
    } catch (...) {
    }
    return 1;
}

void set_worker_cap(unsigned cap) noexcept { g_cap = cap; }

unsigned worker_cap() noexcept {
    const unsigned cap = g_cap.load();
    return cap != 0 ? cap : std::max(1u, std::thread::hardware_concurrency());
}

unsigned background_workers() noexcept {
    const unsigned cap = worker_cap();
    return cap > 3 ? cap - 2 : 1;
}

BelowNormalPriority::BelowNormalPriority() noexcept : previous_(GetThreadPriority(GetCurrentThread())) {
    if (previous_ > THREAD_PRIORITY_BELOW_NORMAL) SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
}

BelowNormalPriority::~BelowNormalPriority() {
    if (previous_ > THREAD_PRIORITY_BELOW_NORMAL) SetThreadPriority(GetCurrentThread(), previous_);
}

WorkerLease::WorkerLease(unsigned wanted) noexcept {
    if (wanted > 1) {
        const unsigned spare = worker_cap() - 1;   // the calling thread is the first worker
        unsigned       out   = g_helpers_out.load();
        for (;;) {
            const unsigned take = out >= spare ? 0 : std::min(wanted - 1, spare - out);
            if (take == 0) break;
            if (g_helpers_out.compare_exchange_weak(out, out + take)) {
                helpers_ = take;
                break;
            }
        }
    }
    unsigned widest = g_widest.load();
    while (count() > widest && !g_widest.compare_exchange_weak(widest, count())) {
    }
}

WorkerLease::~WorkerLease() {
    if (helpers_ != 0) g_helpers_out.fetch_sub(helpers_);
}

}  // namespace echo
