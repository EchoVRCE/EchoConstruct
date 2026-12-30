#include <echo/foundation/secret_ranges.hpp>

#include <atomic>
#include <cstdint>

namespace echo::secret_ranges {
namespace {

// A per-slot sequence lock: odd while the slot is changing. Readers never wait; a reader that sees an odd or moved
// sequence either retries or skips the slot, which the add-before-write / wipe-before-remove rule makes safe.
struct Slot {
    std::atomic<std::uint32_t>  seq{0};
    std::atomic<std::uintptr_t> begin{0};
    std::atomic<std::size_t>    size{0};
};

Slot g_slots[kSlots];

void write_slot(Slot& slot, std::uint32_t odd_seq, std::uintptr_t begin, std::size_t size) noexcept {
    std::atomic_thread_fence(std::memory_order_release);
    slot.begin.store(begin, std::memory_order_relaxed);
    slot.size.store(size, std::memory_order_relaxed);
    slot.seq.store(odd_seq + 1, std::memory_order_release);
}

}  // namespace

int add(const void* p, std::size_t n) noexcept {
    if (!p || n == 0) return -1;
    for (int i = 0; i < kSlots; ++i) {
        Slot& slot = g_slots[i];
        std::uint32_t seq = slot.seq.load(std::memory_order_acquire);
        if ((seq & 1) != 0 || slot.begin.load(std::memory_order_relaxed) != 0) continue;
        if (!slot.seq.compare_exchange_strong(seq, seq + 1, std::memory_order_acq_rel)) continue;
        write_slot(slot, seq + 1, reinterpret_cast<std::uintptr_t>(p), n);
        return i;
    }
    return -1;
}

void remove(int slot_index) noexcept {
    if (slot_index < 0 || slot_index >= kSlots) return;
    Slot& slot = g_slots[slot_index];
    std::uint32_t seq = slot.seq.load(std::memory_order_relaxed);
    if ((seq & 1) != 0 || slot.begin.load(std::memory_order_relaxed) == 0) return;
    if (!slot.seq.compare_exchange_strong(seq, seq + 1, std::memory_order_acq_rel)) return;
    write_slot(slot, seq + 1, 0, 0);
}

void for_each(void (*f)(const void* p, std::size_t n, void* ctx), void* ctx) noexcept {
    if (!f) return;
    for (Slot& slot : g_slots) {
        // A few tries: a slot that keeps changing under a crash is being churned by a live thread, and a
        // consistent read on a later try is what we want; giving up after that only skips a changing slot.
        for (int attempt = 0; attempt < 8; ++attempt) {
            const std::uint32_t before = slot.seq.load(std::memory_order_acquire);
            if ((before & 1) != 0) continue;
            const std::uintptr_t begin = slot.begin.load(std::memory_order_relaxed);
            const std::size_t size = slot.size.load(std::memory_order_relaxed);
            std::atomic_thread_fence(std::memory_order_acquire);
            if (slot.seq.load(std::memory_order_relaxed) != before) continue;
            if (begin != 0) f(reinterpret_cast<const void*>(begin), size, ctx);
            break;
        }
    }
}

}  // namespace echo::secret_ranges
