#include "user_intent.hpp"

#include <atomic>
#include <thread>

namespace echo::shell {
namespace {

// Relaxed: a stray read off the main thread sees some frame and some id, never a torn value, and is then refused.
std::atomic<u64> g_intent_frame{0};
std::atomic<std::thread::id> g_intent_thread{};

}  // namespace

u64 intent_frame() noexcept { return g_intent_frame.load(std::memory_order_relaxed); }

void advance_intent_frame() noexcept {
    g_intent_thread.store(std::this_thread::get_id(), std::memory_order_relaxed);
    g_intent_frame.fetch_add(1, std::memory_order_relaxed);
}

bool on_intent_thread() noexcept {
    const std::thread::id main = g_intent_thread.load(std::memory_order_relaxed);
    return main != std::thread::id{} && main == std::this_thread::get_id();
}

std::string intent_refusal(const UserIntent& i) {
    if (!i) return "Solve lighting (slow) needs a menu, button, shortcut or agent request";
    if (!on_intent_thread()) return "Solve lighting (slow) can start only on the editor's main thread";
    if (i.frame() != intent_frame())
        return "This Solve lighting request is from an earlier frame; use Solve lighting (slow) again";
    return {};
}

}  // namespace echo::shell
