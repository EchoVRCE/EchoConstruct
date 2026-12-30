#pragma once

// Graphics pipeline states created on worker threads. On a cold driver cache the forward pixel
// shader (every ported shader program in one DXIL module) compiles for tens of seconds per pipeline
// state; the render thread draws with stand-ins until the full set is ready.

#include "d3d12_util.hpp"

#include <echo/foundation/gpu_guard.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <memory>
#include <mutex>
#include <string_view>
#include <thread>
#include <vector>

namespace echo::render::dx {

enum class PipelineWait { idle, cancelled, timed_out };

class PipelineCompiler {
public:
    struct Job {
        D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
        Com<ID3D12RootSignature>           root_signature;   // held: a compile may outlive its renderer
        Com<ID3D12PipelineState>           pso;
        HRESULT                            hr{E_PENDING};
        std::atomic<bool>                  done{false};
    };

    PipelineCompiler(ID3D12Device* device, unsigned workers) : shared_(std::make_shared<Shared>()) {
        device->AddRef();
        *shared_->device.put() = device;
        for (unsigned w = 0; w < workers; ++w) threads_.emplace_back([shared = shared_] { run(*shared); });
    }

    // Queued jobs are dropped. A driver compile cannot be cancelled, so a worker still inside one is left
    // to finish on its own: it holds everything it touches (this state, the device, the job's root
    // signature; bytecode and input layouts are static), and the process may exit under it.
    ~PipelineCompiler() {
        bool compiling = false;
        {
            std::lock_guard lock(shared_->mutex);
            stop(*shared_);
            compiling = shared_->running != 0;
        }
        shared_->work_cv.notify_all();
        for (std::thread& t : threads_) {
            if (compiling) t.detach();
            else t.join();
        }
    }

    PipelineCompiler(const PipelineCompiler&) = delete;
    PipelineCompiler& operator=(const PipelineCompiler&) = delete;

    // The desc's root signature is held by the job; its bytecode and input layout must be static.
    // After abandon() the job is never compiled.
    std::shared_ptr<Job> submit(const D3D12_GRAPHICS_PIPELINE_STATE_DESC& desc) {
        auto job = std::make_shared<Job>();
        job->desc = desc;
        if (desc.pRootSignature != nullptr) {
            desc.pRootSignature->AddRef();
            *job->root_signature.put() = desc.pRootSignature;
        }
        {
            std::lock_guard lock(shared_->mutex);
            if (shared_->stopping) return job;
            shared_->queue.push_back(job);
            ++shared_->submitted;
        }
        ++gpusafe::progress().pso_submitted;
        shared_->work_cv.notify_one();
        return job;
    }

    // idle: every job has compiled, or the compiler was abandoned. cancelled: `cancel` was set; the compiler is
    // abandoned within ~20 ms. timed_out: `limit` passed first; queued jobs are dropped and compiles already inside
    // the driver are left to finish on their own (they hold what they touch). A wait with work to wait for logs
    // how it ended; every compile logs its own line.
    PipelineWait wait_idle(const std::atomic<bool>* cancel = nullptr,
                           std::chrono::milliseconds limit = std::chrono::milliseconds::max()) {
        Shared& s = *shared_;
        std::unique_lock lock(s.mutex);
        s.held = false;
        s.work_cv.notify_all();
        const auto finished = [&] { return s.stopping || (s.queue.empty() && s.running == 0); };
        if (finished()) return PipelineWait::idle;
        const auto               started = std::chrono::steady_clock::now();
        const unsigned long long finished_before = s.finished;
        const auto waited_s = [&] { return std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count(); };
        std::fprintf(stderr, "pso-compile: a capture frame waits for %llu of %llu pipelines (%u compiling, %zu queued)\n",
                     s.submitted - s.finished, s.submitted, s.running, s.queue.size());
        PipelineWait outcome = PipelineWait::idle;
        while (!s.done_cv.wait_for(lock, std::chrono::milliseconds(20), finished)) {
            if (cancel != nullptr && cancel->load(std::memory_order_relaxed)) {
                outcome = PipelineWait::cancelled;
                break;
            }
            if (std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started) >= limit) {
                outcome = PipelineWait::timed_out;
                break;
            }
        }
        if (outcome == PipelineWait::timed_out)
            std::fprintf(stderr, "pso-compile: gave up after %.1f s with %llu of %llu done and %u still inside the driver; the queued "
                         "%zu are dropped and the running ones finish on their own\n", waited_s(), s.finished, s.submitted, s.running,
                         s.queue.size());
        else
            std::fprintf(stderr, "pso-compile: %s after %.1f s, %llu pipelines compiled during the wait\n",
                         outcome == PipelineWait::idle ? "idle" : "cancelled", waited_s(), s.finished - finished_before);
        std::fflush(stderr);
        if (outcome != PipelineWait::idle) {
            stop(s);
            s.work_cv.notify_all();
        }
        return outcome;
    }

    bool idle() const {
        std::lock_guard lock(shared_->mutex);
        return shared_->queue.empty() && shared_->running == 0;
    }

    // Keeps queued jobs from starting until released or waited for: a test seam for the stand-in path.
    void hold(bool held) {
        {
            std::lock_guard lock(shared_->mutex);
            shared_->held = held;
        }
        shared_->work_cv.notify_all();
    }

    // For exit: drops the queued jobs and starts no more. Thread-safe against the render thread.
    void abandon() {
        {
            std::lock_guard lock(shared_->mutex);
            stop(*shared_);
        }
        shared_->work_cv.notify_all();
    }

    std::size_t pending() const {
        std::lock_guard lock(shared_->mutex);
        return shared_->queue.size() + shared_->running;
    }

    unsigned peak_compiling() const {
        std::lock_guard lock(shared_->mutex);
        return shared_->peak_running;
    }

private:
    struct Shared {
        Com<ID3D12Device>                device;
        std::mutex                       mutex;
        std::condition_variable          work_cv;
        std::condition_variable          done_cv;
        std::deque<std::shared_ptr<Job>> queue;
        unsigned                         running{};
        unsigned                         peak_running{};
        unsigned long long               submitted{};
        unsigned long long               finished{};
        bool                             stopping{};
        bool                             held{};
    };

    // ECHO_PROBESAFE_PLANT=pso_stall, the hardware script's stall rehearsal: every worker sleeps forever in place of its
    // first compile, a compile that never returns.
    static bool stall_planted() {
        static const bool planted = [] {
            char        text[32]{};
            const DWORD n = GetEnvironmentVariableA("ECHO_PROBESAFE_PLANT", text, sizeof text);
            return n > 0 && n < sizeof text && std::string_view(text) == "pso_stall";
        }();
        return planted;
    }

    // Under the mutex.
    static void stop(Shared& s) {
        s.stopping = true;
        s.queue.clear();
        s.done_cv.notify_all();
    }

    static void run(Shared& s) {
        // Below the render and UI threads: a frame must not wait on a background compile for a core.
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
        std::unique_lock lock(s.mutex);
        for (;;) {
            s.work_cv.wait(lock, [&] { return s.stopping || (!s.held && !s.queue.empty()); });
            if (s.stopping) return;
            std::shared_ptr<Job> job = std::move(s.queue.front());
            s.queue.pop_front();
            ++s.running;
            s.peak_running = std::max(s.peak_running, s.running);
            lock.unlock();
            gpusafe::Progress& progress = gpusafe::progress();
            ++progress.pso_compiling;
            if (stall_planted())
                for (;;) Sleep(1000);
            const auto started = std::chrono::steady_clock::now();
            job->hr = s.device->CreateGraphicsPipelineState(&job->desc, IID_PPV_ARGS(job->pso.put()));
            const double  ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
            const HRESULT hr = job->hr;
            job->done.store(true, std::memory_order_release);
            job.reset();
            --progress.pso_compiling;
            ++progress.pso_finished;
            lock.lock();
            --s.running;
            ++s.finished;
            std::fprintf(stderr, "pso-compile: pipeline %llu of %llu %s in %.0f ms (%u compiling, %zu queued)\n", s.finished,
                         s.submitted, SUCCEEDED(hr) ? "compiled" : "FAILED", ms, s.running, s.queue.size());
            std::fflush(stderr);
            s.done_cv.notify_all();
        }
    }

    std::shared_ptr<Shared>  shared_;
    std::vector<std::thread> threads_;
};

}  // namespace echo::render::dx
