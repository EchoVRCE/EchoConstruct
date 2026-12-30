#include <echo/scripting/runtime.hpp>

namespace echo::script::runtime {
namespace {

// Every sentinel is released the same way: if we are holding one, drop our reference and forget it.
// Nulling after the decrement is what makes a second call a no-op rather than a double release.
void release(i32*& sentinel) noexcept {
    if (sentinel != nullptr) {
        --*sentinel;
        sentinel = nullptr;
    }
}

}  // namespace

void free_thread(Thread& thread) noexcept {
    thread.currentnode = -1;

    if (thread.data != nullptr) {
        --thread.data->refcount;
        thread.data = nullptr;
    }

    release(thread.event_sentinel);
    release(thread.function_complete_sentinel);
    release(thread.function_semaphor_sentinel);
    release(thread.timeline_sentinel);
    release(thread.while_sentinel);
    release(thread.forloop_sentinel);
    release(thread.repeat_sentinel);
    release(thread.r15playcinobjective_sentinel);

    thread.externalfunctioncallmemslot = -1;
    thread.rootexternalfunctioncallmemslot = -1;
}

}  // namespace echo::script::runtime
