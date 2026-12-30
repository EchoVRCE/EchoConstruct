#pragma once

#include <atomic>
#include <utility>

namespace echo::script {

// Thrown out of a lift whose answer nobody waits for any more. Not a refusal: the script was not judged.
struct LiftStopped {};

inline thread_local const std::atomic<bool>* lift_stop = nullptr;

// While it lives, the lifts on this thread end with LiftStopped once `stop` is set. The lifter's globals may be half
// written then, so nothing may be lifted in this process afterwards.
class ScopedLiftStop {
public:
    explicit ScopedLiftStop(const std::atomic<bool>& stop) : outer_(std::exchange(lift_stop, &stop)) {}
    ~ScopedLiftStop() { lift_stop = outer_; }
    ScopedLiftStop(const ScopedLiftStop&) = delete;
    ScopedLiftStop& operator=(const ScopedLiftStop&) = delete;

private:
    const std::atomic<bool>* outer_;
};

inline void end_stopped_lift() {
    if (lift_stop != nullptr && lift_stop->load(std::memory_order_relaxed)) throw LiftStopped{};
}

}  // namespace echo::script
