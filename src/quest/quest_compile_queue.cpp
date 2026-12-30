#include <echo/quest/quest_compile_queue.hpp>

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <algorithm>
#include <condition_variable>
#include <list>
#include <map>
#include <mutex>
#include <thread>

namespace echo::quest {

namespace {

struct Waiter { std::function<void(const CompileResult&)> done; u64 generation; Priority priority; };

struct Job {
    ProgramKey key{};
    QuestCompileQueue::Module module;
    std::span<const u32> borrowed;     // the V10 mutant only: a job that does not own its words
    std::vector<Waiter> waiters;
    std::list<std::shared_ptr<Job>>* queue = nullptr;   // null once a worker took it
    std::list<std::shared_ptr<Job>>::iterator at;
};
using JobPtr = std::shared_ptr<Job>;

bool has_open_waiter(const Job& job) {
    return std::any_of(job.waiters.begin(), job.waiters.end(), [](const Waiter& w) { return w.priority == Priority::OpenLevel; });
}

}  // namespace

struct QuestCompileQueue::State {
    std::shared_ptr<IQuestCompiler> compiler;
    std::shared_ptr<QuestShaderCache> cache;
    std::string identity;

    std::mutex m;                         // push, pop, dedupe, promote, drop: never held across work
    std::condition_variable work, idle;
    std::list<JobPtr> open, warm;
    std::map<ProgramKey, JobPtr> by_key;  // queued and running
    std::atomic<bool> cancelled{false};
    std::mutex deliver;                   // store + done; shutdown takes it to set `cancelled`
    std::vector<std::thread> workers;

    std::atomic<u32> queued{0}, running{0}, finished{0}, refused{0};
    std::mutex times_m;
    std::vector<f32> times;
    std::atomic<f32> p50{0}, p95{0}, max{0};
    std::atomic<double> total{0};

    void record(f32 ms) {
        std::lock_guard l(times_m);
        times.push_back(ms);
        std::vector<f32> sorted = times;
        std::sort(sorted.begin(), sorted.end());
        p50 = sorted[(sorted.size() - 1) / 2];
        p95 = sorted[(sorted.size() - 1) * 95 / 100];
        max = sorted.back();
        total = total + ms;
    }
};

namespace {

CompileResult run_job(QuestCompileQueue::State& st, const Job& job) {
    CompileResult r;
    r.key = job.key;
    const auto start = std::chrono::steady_clock::now();
    const std::span<const u32> words = job.module ? std::span<const u32>(*job.module) : job.borrowed;
    try {
        std::vector<Diagnostic> notes;
        if (st.cache) {
            if (std::optional<QuestProgram> hit = st.cache->load(job.key, &notes)) {
                r.program = std::make_shared<const QuestProgram>(std::move(*hit));
                r.from_cache = true;
            }
        }
        if (!r.program) {
            Result<QuestProgram> built = build_quest_program(words, *st.compiler);
            if (built.ok()) {
                QuestProgram& p = built.value();
                p.notes.insert(p.notes.end(), notes.begin(), notes.end());
                r.program = std::make_shared<const QuestProgram>(std::move(p));
            } else {
                r.refusal.assign(built.diagnostics().begin(), built.diagnostics().end());
                if (r.refusal.empty()) r.refusal.push_back(Diagnostic{Severity::Blocking, "QSH.COMPILE.FAIL", "the build returned no program", "quest compile queue", std::nullopt});
            }
        }
    } catch (const LockGuardViolation& e) {
        r.program.reset();
        r.refusal = {driver_lock_refusal(e.what())};
    } catch (const std::exception& e) {
        r.program.reset();
        r.refusal = {Diagnostic{Severity::Blocking, "QSH.COMPILE.FAIL", std::string("compile job threw: ") + e.what(), "quest compile queue", std::nullopt}};
    }
    r.ms = std::chrono::duration<f32, std::milli>(std::chrono::steady_clock::now() - start).count();
    return r;
}

void worker_main(std::shared_ptr<QuestCompileQueue::State> st, bool first) {
    set_thread_role(ThreadRole::QuestWorker);
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    if (first) {
        try { st->compiler->warm(); } catch (const std::exception&) {}
    }
    for (;;) {
        JobPtr job;
        {
            std::unique_lock l(st->m);
            st->work.wait(l, [&] { return st->cancelled || !st->open.empty() || !st->warm.empty(); });
            if (st->cancelled) return;
            std::list<JobPtr>& q = st->open.empty() ? st->warm : st->open;
            job = q.front();
            q.pop_front();
            job->queue = nullptr;
            --st->queued;
            ++st->running;
        }
        const CompileResult result = run_job(*st, *job);
        std::unique_lock deliver(st->deliver);
        if (st->cancelled) { --st->running; return; }
        if (result.program && !result.from_cache && st->cache) st->cache->store(*result.program);
        std::vector<Waiter> waiters;
        {
            std::lock_guard l(st->m);
            st->by_key.erase(job->key);
            waiters = std::move(job->waiters);
            --st->running;
            ++(result.program ? st->finished : st->refused);
        }
        st->record(result.ms);
        for (const Waiter& w : waiters) w.done(result);
        deliver.unlock();
        st->idle.notify_all();
    }
}

}  // namespace

QuestCompileQueue::QuestCompileQueue(std::shared_ptr<IQuestCompiler> compiler, std::shared_ptr<QuestShaderCache> cache, u32 threads)
    : state_(std::make_shared<State>()) {
    state_->compiler = std::move(compiler);
    state_->cache = std::move(cache);
    state_->identity = std::string(state_->compiler->identity());
    const u32 count = std::max<u32>(1, std::min<u32>(threads, std::max(1u, std::thread::hardware_concurrency() / 2)));
    for (u32 i = 0; i < count; ++i) state_->workers.emplace_back(worker_main, state_, i == 0);
}

QuestCompileQueue::~QuestCompileQueue() { shutdown(); }

void QuestCompileQueue::request(Module fs_module, Priority priority, u64 generation, std::function<void(const CompileResult&)> done) {
    State& st = *state_;
    if (st.cancelled) return;
    if (!fs_module || fs_module->empty()) {
        CompileResult r;
        r.refusal.push_back(Diagnostic{Severity::Blocking, "QSH.SPV.DECODE", "the compile request carried no module words", "quest compile queue", std::nullopt});
        ++st.refused;
        done(r);
        return;
    }
    const ProgramKey key = QuestShaderCache::key_of(*fs_module, st.identity);
    {
        std::lock_guard l(st.m);
        if (st.cancelled) return;
        if (const auto found = st.by_key.find(key); found != st.by_key.end()) {
            Job& job = *found->second;
            job.waiters.push_back({std::move(done), generation, priority});
            if (priority == Priority::OpenLevel && job.queue == &st.warm) {
                st.open.splice(st.open.end(), st.warm, job.at);
                job.queue = &st.open;
            }
            return;
        }
        auto job = std::make_shared<Job>();
        job->key = key;
        if (qsh_test_seams().queue_borrows_module) job->borrowed = *fs_module;
        else job->module = std::move(fs_module);
        job->waiters.push_back({std::move(done), generation, priority});
        std::list<JobPtr>& q = priority == Priority::OpenLevel ? st.open : st.warm;
        job->queue = &q;
        job->at = q.insert(q.end(), job);
        st.by_key.emplace(key, std::move(job));
        ++st.queued;
    }
    st.work.notify_one();
}

void QuestCompileQueue::drop_generation_below(u64 generation) {
    State& st = *state_;
    {
        std::lock_guard l(st.m);
        for (auto it = st.open.begin(); it != st.open.end();) {
            Job& job = **it;
            std::erase_if(job.waiters, [&](const Waiter& w) { return w.priority == Priority::OpenLevel && w.generation < generation; });
            const auto next = std::next(it);
            if (job.waiters.empty()) {
                st.by_key.erase(job.key);
                st.open.erase(it);
                --st.queued;
            } else if (!has_open_waiter(job)) {
                st.warm.splice(st.warm.end(), st.open, it);
                job.queue = &st.warm;
            }
            it = next;
        }
    }
    st.idle.notify_all();
}

QuestCompileQueue::Stats QuestCompileQueue::stats() const {
    const State& st = *state_;
    return {st.queued, st.running, st.finished, st.refused, st.p50, st.p95, st.max, st.total};
}

bool QuestCompileQueue::wait_idle(std::chrono::milliseconds limit, const std::atomic<bool>* cancel, std::vector<Diagnostic>* why) {
    if (this_thread_holds_driver_lock()) {
        if (why) why->push_back(driver_lock_refusal("wait_idle was called while this thread holds the GPU driver lock"));
        return false;
    }
    State& st = *state_;
    const auto deadline = std::chrono::steady_clock::now() + limit;
    std::unique_lock l(st.m);
    for (;;) {
        if (st.by_key.empty()) return true;
        if ((cancel && *cancel) || st.cancelled || std::chrono::steady_clock::now() >= deadline) return false;
        st.idle.wait_until(l, std::min(deadline, std::chrono::steady_clock::now() + std::chrono::milliseconds(10)));
    }
}

void QuestCompileQueue::shutdown() {
    require_no_driver_lock("QuestCompileQueue::shutdown");
    State& st = *state_;
    {
        std::lock_guard deliver(st.deliver);
        st.cancelled = true;
    }
    std::vector<std::thread> workers;
    {
        std::lock_guard l(st.m);
        st.open.clear();
        st.warm.clear();
        st.by_key.clear();
        st.queued = 0;
        workers = std::move(st.workers);
    }
    st.work.notify_all();
    st.idle.notify_all();
    for (std::thread& t : workers) {
        if (t.get_id() == std::this_thread::get_id()) t.detach();
        else if (qsh_test_seams().shutdown_skips_join) t.detach();
        else t.join();
    }
}

}  // namespace echo::quest
