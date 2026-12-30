// QOPEN-FIX: the editor's GPU texture encoder factory takes the driver lock the UI thread holds around each frame.
// L1 asks for a worker pool on a thread holding render::FrameDriverLock, every job making the preferred encoder
// through a factory that takes that lock; it must finish (the guard keeps the pool on the locked thread) instead
// of joining helpers that wait on the lock forever. --mutant no-guard turns the guard off, as before the fix: L1
// then hangs and fails at its timeout. L2: the same jobs on a background thread finish while a frame loop keeps
// taking the lock, with helpers. L3: a hold over the budget is counted and reported with its label.
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <echo/codecs/bc_encoder.hpp>
#include <echo/foundation/worker_pool.hpp>
#include <echo/renderer/bake.hpp>

namespace {

using namespace std::chrono_literals;

int         g_failures = 0;
std::string g_reported;

void check(bool ok, const std::string& what) {
    std::printf("%s: %s\n", ok ? "PASS" : "FAIL", what.c_str());
    if (!ok) ++g_failures;
}

[[noreturn]] void fail_hung(const std::string& what) {
    check(false, what);
    std::printf("qopen_lock_tests: FAIL (%d failed)\n", g_failures);
    std::fflush(stdout);
    std::_Exit(1);   // the hung threads can never be joined
}

// Runs body on its own thread; a run past `limit` fails the whole test without waiting for it.
void run_within(std::chrono::seconds limit, const std::string& what, const std::function<void()>& body) {
    std::mutex              mutex;
    std::condition_variable finished;
    bool                    done = false;
    std::thread             runner([&] {
        body();
        const std::lock_guard lock(mutex);
        done = true;
        finished.notify_one();
    });
    std::unique_lock lock(mutex);
    if (!finished.wait_for(lock, limit, [&] { return done; }))
        fail_hung(what + " (deadlock: still running after " + std::to_string(limit.count()) + " s)");
    lock.unlock();
    runner.join();
}

// The jobs of a Quest stage: each one makes the preferred encoder, as convert_quest_texture does.
unsigned make_encoders_on_workers(unsigned jobs) {
    std::atomic<unsigned> next{0}, made{0};
    echo::run_on_workers(jobs, [&](unsigned, unsigned) {
        while (next.fetch_add(1) < jobs)
            if (echo::codecs::make_preferred_bc_encoder()) made.fetch_add(1);
    });
    return made.load();
}

}  // namespace

int main(int argc, char** argv) {
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg = argv[i];
        if (arg == "--mutant" && i + 1 < argc && std::string_view(argv[i + 1]) == "no-guard") {
            echo::enforce_marked_lock_guard(false);
            ++i;
        } else {
            std::fprintf(stderr, "usage: qopen_lock_tests [--mutant no-guard]\n");
            return 2;
        }
    }
    echo::set_worker_cap(4);
    echo::set_marked_lock_reporter([](const char* message) { g_reported += std::string(message) + "\n"; });
    std::atomic<unsigned> factory_calls{0};
    static std::atomic<unsigned>* calls = &factory_calls;
    echo::codecs::set_preferred_bc_encoder([]() -> std::unique_ptr<echo::codecs::BcEncoder> {
        const std::lock_guard driver(echo::render::driver_mutex());   // as render::make_gpu_bc_encoder does
        calls->fetch_add(1);
        std::this_thread::sleep_for(1ms);
        return nullptr;   // the CPU encoder stands in
    });

    constexpr unsigned kJobs = 48;
    unsigned           made  = 0;
    const unsigned     refusals_before = echo::marked_lock_pool_refusals();
    run_within(10s, "L1 a worker pool asked for under the frame's driver lock finishes", [&] {
        const echo::render::FrameDriverLock frame("qopen_lock_tests L1");
        made = make_encoders_on_workers(kJobs);
    });
    check(made == kJobs && factory_calls.load() == kJobs,
          "L1 every job made its encoder through the locking factory (" + std::to_string(made) + " of " + std::to_string(kJobs) + ")");
    check(echo::marked_lock_pool_refusals() == refusals_before + 1, "L1 the guard ran the pool on the locked thread and reported it");
    check(g_reported.find("worker pool of 48") != std::string::npos, "L1 the report names the pool");

    std::atomic<bool>     job_done{false};
    std::atomic<unsigned> frames{0};
    unsigned              background_made = 0;
    const unsigned        refusals_l2     = echo::marked_lock_pool_refusals();
    run_within(20s, "L2 the jobs on a background thread finish while frames hold the lock", [&] {
        std::thread job([&] {
            background_made = make_encoders_on_workers(kJobs);
            job_done = true;
        });
        while (!job_done) {
            {
                const echo::render::FrameDriverLock frame("qopen_lock_tests L2 frame");
                std::this_thread::sleep_for(4ms);
            }
            frames.fetch_add(1);
            std::this_thread::sleep_for(1ms);
        }
        job.join();
    });
    check(background_made == kJobs, "L2 every background job made its encoder (" + std::to_string(background_made) + ")");
    check(frames.load() > 0, "L2 the frame loop kept drawing during the job (" + std::to_string(frames.load()) + " frames)");
    check(echo::marked_lock_pool_refusals() == refusals_l2, "L2 the unlocked background pool kept its helpers");

    const unsigned overruns = echo::marked_lock_overruns();
    {
        const echo::render::FrameDriverLock frame("budget probe");
        std::this_thread::sleep_for(echo::marked_lock_budget + 100ms);
    }
    check(echo::marked_lock_overruns() == overruns + 1, "L3 a hold over the budget is counted");
    check(g_reported.find("budget probe held the driver lock") != std::string::npos, "L3 the report names the holder");
    {
        const echo::render::FrameDriverLock frame("short hold");
    }
    check(echo::marked_lock_overruns() == overruns + 1, "L3 a short hold is not reported");

    echo::codecs::set_preferred_bc_encoder({});
    std::printf("qopen_lock_tests: %s (%d failed)\n", g_failures == 0 ? "PASS" : "FAIL", g_failures);
    return g_failures == 0 ? 0 : 1;
}
