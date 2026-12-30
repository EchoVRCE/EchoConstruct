#pragma once

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <functional>
#include <future>
#include <mutex>
#include <thread>
#include <type_traits>
#include <utility>

namespace echo::ui {

// Every background job the editor starts. A job's future is often a static, destroyed after the function-local statics
// its work reads (lift caches, instruction tables), so exit() waits here for all of them before static destruction.
class AppJobs {
public:
    void started() {
        std::lock_guard lock(mutex_);
        ++running_;
    }
    void finished() {
        std::lock_guard lock(mutex_);
        if (--running_ == 0) idle_.notify_all();
    }
    void wait_idle() {
        std::unique_lock lock(mutex_);
        idle_.wait(lock, [&] { return running_ == 0; });
    }

private:
    std::mutex              mutex_;
    std::condition_variable idle_;
    std::size_t             running_ = 0;
};

// Defined in app_exit.cpp: from the first job on, the program's exit() stops and joins every job before the CRT starts
// static destruction, whatever the program's main does.
void join_jobs_before_exit();

// Set when the editor closes: a job that waits for another program ends it and returns.
inline std::atomic<bool> app_closing{false};

// Never destroyed: a job that returns during static destruction still finds it.
inline AppJobs& app_jobs() {
    static AppJobs* const jobs = [] {
        join_jobs_before_exit();
        return new AppJobs;
    }();
    return *jobs;
}

// True on a thread while it runs a counted job: an exit() called from a job cannot wait for itself.
inline thread_local bool running_app_job = false;

// std::async(std::launch::async, work, args...), counted from the launch until the work returns. The editor starts
// every background job through this, never through std::async, so shutdown can wait for all of them.
template <class F, class... Args>
auto app_async(F&& work, Args&&... args) {
    struct Finished {
        ~Finished() {
            running_app_job = false;
            app_jobs().finished();
        }
    };
    app_jobs().started();
    try {
        return std::async(
            std::launch::async,
            [work = std::forward<F>(work)](auto&&... in) mutable {
                running_app_job = true;
                const Finished finished;
                return std::invoke(std::move(work), std::forward<decltype(in)>(in)...);
            },
            std::forward<Args>(args)...);
    } catch (...) {
        app_jobs().finished();
        throw;
    }
}

// A counted job on a thread nobody joins: exit still waits for it in wait_for_app_jobs.
template <class F>
void app_detach(F&& work) {
    struct Finished {
        ~Finished() {
            running_app_job = false;
            app_jobs().finished();
        }
    };
    app_jobs().started();
    try {
        std::thread([work = std::forward<F>(work)]() mutable {
            running_app_job = true;
            const Finished finished;
            std::invoke(std::move(work));
        }).detach();
    } catch (...) {
        app_jobs().finished();
        throw;
    }
}

// std::launch::async starts the work through app_async. std::launch::deferred starts no thread: the work runs on the
// thread that first waits on the future, so exit has nothing to wait for.
template <class F>
std::future<std::invoke_result_t<std::decay_t<F>>> app_launch(std::launch where, F&& work) {
    if (where == std::launch::deferred) return std::async(std::launch::deferred, std::forward<F>(work));
    return app_async(std::forward<F>(work));
}

// Blocks until every job started through app_async or app_detach has returned. stop_app_jobs (app_exit.hpp) calls it
// after the jobs that need a stop request have had it.
inline void wait_for_app_jobs() { app_jobs().wait_idle(); }

}  // namespace echo::ui
