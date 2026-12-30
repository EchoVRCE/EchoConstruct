#pragma once
// QSH C4b: off-frame, off-load compile scheduling. Workers own the compiler and the cache through shared_ptr; a job
// owns its module words. No worker and no done callback ever takes the GPU driver lock (C5).

#include <echo/quest/quest_shader_cache.hpp>

#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <vector>

namespace echo::quest {

enum class Priority : u8 { OpenLevel = 0, WarmUp = 1 };

struct CompileResult { std::array<u8, 32> key{}; std::shared_ptr<const QuestProgram> program; std::vector<Diagnostic> refusal; bool from_cache = false; f32 ms = 0; };

class QuestCompileQueue {
public:
    using Module = std::shared_ptr<const std::vector<u32>>;

    QuestCompileQueue(std::shared_ptr<IQuestCompiler>, std::shared_ptr<QuestShaderCache>, u32 threads);
    ~QuestCompileQueue();
    QuestCompileQueue(const QuestCompileQueue&) = delete;
    QuestCompileQueue& operator=(const QuestCompileQueue&) = delete;

    // Never blocks on work. Dedupes by key; an OpenLevel request promotes a queued WarmUp job of the same key. A null
    // or empty module is refused through done (QSH.SPV.DECODE) on the calling thread. After shutdown() it is a no-op.
    void request(Module fs_module, Priority, u64 generation, std::function<void(const CompileResult&)> done);
    void drop_generation_below(u64 generation);   // queued OpenLevel waiters of older levels go; warm-up waiters stay

    struct Stats { u32 queued, running, finished, refused; f32 p50_ms, p95_ms, max_ms; double total_ms; };
    Stats stats() const;

    // Capture frames only. Under the driver lock it returns false at once with QSH.THREAD.DRIVER_LOCK in `why`.
    bool wait_idle(std::chrono::milliseconds limit, const std::atomic<bool>* cancel, std::vector<Diagnostic>* why = nullptr);
    // Idempotent: cancel, drop the queued jobs, join. No store() and no done run after it begins. Never call it from done.
    void shutdown();

    struct State;

private:
    std::shared_ptr<State> state_;
};

}  // namespace echo::quest
