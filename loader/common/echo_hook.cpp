#include "echo_hook.hpp"

#include <cstring>

#include <windows.h>
#include <tlhelp32.h>

namespace echo::loader {
namespace {

// One 64-byte slot per hook holds both stubs:
//   +0   relay       jmp [rip+0]; qword detour            (14 bytes)
//   +16  trampoline  <relocated prologue>; jmp [rip+0]; qword target+length
// 16 + kMaxRelocatedBytes + 14 = 56, so 64 leaves the next slot 16-byte aligned.
constexpr std::size_t kSlotBytes  = 64;
constexpr std::size_t kRelayAt    = 0;
constexpr std::size_t kTrampAt    = 16;
constexpr std::size_t kAbsJmpSize = 14;
constexpr std::size_t kRelJmpSize = 5;
static_assert(kTrampAt + kMaxRelocatedBytes + kAbsJmpSize <= kSlotBytes);

// Releases a reserved pool unless the install that reserved it succeeded and took ownership.
class PoolOwner {
public:
    explicit PoolOwner(void* p) noexcept : p_(p) {}
    ~PoolOwner() { if (p_ != nullptr) VirtualFree(p_, 0, MEM_RELEASE); }
    PoolOwner(const PoolOwner&)            = delete;
    PoolOwner& operator=(const PoolOwner&) = delete;

    void* get() const noexcept { return p_; }
    void* release() noexcept { void* p = p_; p_ = nullptr; return p; }

private:
    void* p_;
};

void write_abs_jmp(std::uint8_t* at, std::uintptr_t destination) noexcept {
    at[0] = 0xFF;  // jmp qword ptr [rip+0]
    at[1] = 0x25;
    at[2] = at[3] = at[4] = at[5] = 0x00;
    std::memcpy(at + 6, &destination, sizeof destination);
}

// Reads n bytes that may not be mapped. Kept free of anything needing unwinding so __try is legal.
bool try_read(const void* from, std::uint8_t* dst, std::size_t n) noexcept {
    __try {
        std::memcpy(dst, from, n);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

const PrologueGuard* find_guard(std::span<const PrologueGuard> guards, std::uint32_t rva) noexcept {
    for (const PrologueGuard& g : guards) {
        if (g.rva == rva) return &g;
    }
    return nullptr;
}

// Suspends every thread but our own. Returns the handles it actually suspended.
void suspend_others(std::vector<HANDLE>& out) {
    const DWORD self_pid = GetCurrentProcessId();
    const DWORD self_tid = GetCurrentThreadId();
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap == INVALID_HANDLE_VALUE) return;

    // Size `out` before the first SuspendThread: a suspended thread may hold the heap lock, and the
    // plugin installs from DllMain, where a heap deadlock cannot even be diagnosed.
    std::size_t count = 0;
    THREADENTRY32 te{};
    te.dwSize = sizeof te;
    if (Thread32First(snap, &te)) {
        do {
            if (te.th32OwnerProcessID == self_pid) ++count;
        } while (Thread32Next(snap, &te));
    }
    out.reserve(out.size() + count);

    te = THREADENTRY32{};
    te.dwSize = sizeof te;
    if (Thread32First(snap, &te)) {
        do {
            if (te.th32OwnerProcessID != self_pid || te.th32ThreadID == self_tid) continue;
            HANDLE h = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT, FALSE, te.th32ThreadID);
            if (h == nullptr) continue;
            if (SuspendThread(h) == static_cast<DWORD>(-1)) {
                CloseHandle(h);
                continue;
            }
            out.push_back(h);
        } while (Thread32Next(snap, &te));
    }
    CloseHandle(snap);
}

void resume_all(std::vector<HANDLE>& handles) {
    for (HANDLE h : handles) {
        ResumeThread(h);
        CloseHandle(h);
    }
    handles.clear();
}

bool any_thread_inside(const std::vector<HANDLE>& handles,
                       std::span<const AppliedPatch> patches) noexcept {
    for (HANDLE h : handles) {
        CONTEXT ctx{};
        ctx.ContextFlags = CONTEXT_CONTROL;
        if (!GetThreadContext(h, &ctx)) return true;   // cannot prove it is clear -- treat as inside
        for (const AppliedPatch& p : patches) {
            if (rip_in_patch(ctx.Rip, p.target, p.length)) return true;
        }
    }
    return false;
}

}  // namespace

const char* hook_status_name(HookStatus s) noexcept {
    switch (s) {
        case HookStatus::Ok:                     return "ok";
        case HookStatus::RefusedEmptyRequests:   return "refused-empty-requests";
        case HookStatus::RefusedEmptyGuardTable: return "refused-empty-guard-table";
        case HookStatus::RefusedGuardMismatch:   return "refused-guard-mismatch";
        case HookStatus::RefusedRelocationRange: return "refused-relocation-range";
        case HookStatus::RefusedRelocationSplit: return "refused-relocation-split";
        case HookStatus::RefusedRelocationBytes: return "refused-relocation-bytes";
        case HookStatus::RefusedRelocationRipForm: return "refused-relocation-rip-form";
        case HookStatus::RefusedRelocationRipTarget: return "refused-relocation-rip-target";
        case HookStatus::RefusedNoNearMemory:    return "refused-no-near-memory";
        case HookStatus::RefusedProtect:         return "refused-protect";
        case HookStatus::RefusedThreadInPatch:   return "refused-thread-in-patch";
        case HookStatus::RefusedAlreadyInstalled: return "refused-already-installed";
    }
    return "unknown";
}

bool rip_in_patch(std::uintptr_t rip, std::uintptr_t target, std::size_t length) noexcept {
    return rip > target && rip < target + length;
}

Relocation relocate_prologue(const PinnedPatch& pin, const std::uint8_t* stolen, std::uintptr_t module_base,
                             std::uint8_t* out) noexcept {
    const std::size_t n = pin.relocate;
    if (pin.rip_load_at == kNoRipLoad) {
        std::memcpy(out, stolen, n);
        return {HookStatus::Ok, n};
    }
    const std::size_t at = pin.rip_load_at;
    if (at + kRipLoadBytes > n || !is_pinned_boundary(pin, at) || !is_pinned_boundary(pin, at + kRipLoadBytes)) {
        return {HookStatus::RefusedRelocationRipForm, 0};
    }
    const std::uint8_t rex = stolen[at], opcode = stolen[at + 1], modrm = stolen[at + 2];
    if ((rex & 0xFB) != 0x48 || opcode != 0x8B || (modrm & 0xC7) != 0x05) return {HookStatus::RefusedRelocationRipForm, 0};
    const unsigned reg = ((rex & 0x04u) << 1) | ((modrm >> 3) & 7u);
    if ((reg & 7u) == 4 || (reg & 7u) == 5) return {HookStatus::RefusedRelocationRipForm, 0};

    std::int32_t disp = 0;
    std::memcpy(&disp, stolen + at + 3, sizeof disp);
    const std::uintptr_t next = module_base + pin.rva + at + kRipLoadBytes;
    const std::uintptr_t target = next + static_cast<std::uintptr_t>(static_cast<std::intptr_t>(disp));
    if (target != module_base + pin.rip_target_rva) return {HookStatus::RefusedRelocationRipTarget, 0};
    std::uint64_t emitted = target;
#ifdef EMK2_MUTANT_RELOC_DISP
    emitted += 8;
#endif

    const auto high = static_cast<std::uint8_t>(reg >> 3);
    std::size_t w = 0;
    std::memcpy(out, stolen, at);
    w += at;
    out[w++] = static_cast<std::uint8_t>(0x48 | high);                          // REX.W, B = high bit
    out[w++] = static_cast<std::uint8_t>(0xB8 | (reg & 7u));                    // mov r64, imm64
    std::memcpy(out + w, &emitted, sizeof emitted);
    w += sizeof emitted;
    out[w++] = static_cast<std::uint8_t>(0x48 | (high << 2) | high);            // REX.W, R = B = high bit
    out[w++] = 0x8B;                                                            // mov r64, [r64]
    out[w++] = static_cast<std::uint8_t>(((reg & 7u) << 3) | (reg & 7u));
    std::memcpy(out + w, stolen + at + kRipLoadBytes, n - at - kRipLoadBytes);
    w += n - at - kRipLoadBytes;
    return {HookStatus::Ok, w};
}

bool LiveModuleBytes::read(std::uint32_t rva, std::uint8_t* dst, std::size_t n) const {
    return try_read(reinterpret_cast<const void*>(base_ + rva), dst, n);
}

void* reserve_near(std::uintptr_t anchor, std::size_t bytes, std::uintptr_t max_displacement) noexcept {
    SYSTEM_INFO si{};
    GetSystemInfo(&si);
    const std::uintptr_t granularity = si.dwAllocationGranularity;
    if (granularity == 0) return nullptr;

    const std::uintptr_t lowest  = reinterpret_cast<std::uintptr_t>(si.lpMinimumApplicationAddress);
    const std::uintptr_t highest = reinterpret_cast<std::uintptr_t>(si.lpMaximumApplicationAddress);
    const std::uintptr_t lo = anchor > max_displacement ? anchor - max_displacement : lowest;
    const std::uintptr_t hi = anchor + max_displacement < anchor ? highest : anchor + max_displacement;
    if (hi < lowest || lo > highest) return nullptr;

    const std::uintptr_t start = (anchor / granularity) * granularity;
    for (std::uintptr_t step = granularity; step <= max_displacement; step += granularity) {
        for (int direction = 0; direction < 2; ++direction) {
            const std::uintptr_t at = direction == 0 ? start + step : start - step;
            if (direction == 0 && (at < start || at + bytes > hi || at + bytes > highest)) continue;
            if (direction == 1 && (at > start || at < lo || at < lowest)) continue;

            MEMORY_BASIC_INFORMATION mbi{};
            if (VirtualQuery(reinterpret_cast<void*>(at), &mbi, sizeof mbi) == 0) continue;
            if (mbi.State != MEM_FREE || mbi.RegionSize < bytes) continue;

            void* got = VirtualAlloc(reinterpret_cast<void*>(at), bytes, MEM_COMMIT | MEM_RESERVE,
                                     PAGE_READWRITE);
            if (got != nullptr) return got;
        }
    }
    return nullptr;
}

HookSet::~HookSet() { uninstall(); }

HookStatus HookSet::install(std::uintptr_t module_base, std::span<const HookRequest> requests,
                            const ByteSource& src, std::span<const PrologueGuard> guards,
                            std::vector<GuardFailure>& failures) {
    failures.clear();
    if (requests.empty()) return HookStatus::RefusedEmptyRequests;
    if (guards.empty())   return HookStatus::RefusedEmptyGuardTable;
    if (!applied_.empty()) return HookStatus::RefusedAlreadyInstalled;

    // 1. The S4 guard, over the whole pinned table -- not just the sites we are about to patch.
    //    A build that differs anywhere in the table is a build these RVAs are not valid for.
    if (!verify_prologues(src, failures, guards)) return HookStatus::RefusedGuardMismatch;

    // 2. Every pinned relocation length must be usable and covered by what the guard just verified,
    //    and the bytes to relocate must be the bytes the guard pinned. Without this second check the
    //    relocation length and the guard could drift apart silently.
    for (const HookRequest& r : requests) {
        if (r.patch.relocate < kRelJmpSize || r.patch.relocate > kPrologueBytes) {
            return HookStatus::RefusedRelocationRange;
        }
        if (!is_pinned_boundary(r.patch, r.patch.relocate)) return HookStatus::RefusedRelocationSplit;
        const PrologueGuard* g = find_guard(guards, r.patch.rva);
        if (g == nullptr) return HookStatus::RefusedRelocationBytes;

        std::uint8_t live[kPrologueBytes]{};
        if (!src.read(r.patch.rva, live, r.patch.relocate)) return HookStatus::RefusedRelocationBytes;
        if (std::memcmp(live, g->expected.data(), r.patch.relocate) != 0) {
            return HookStatus::RefusedRelocationBytes;
        }
        std::uint8_t relocated[kMaxRelocatedBytes]{};
        if (const Relocation rel = relocate_prologue(r.patch, live, module_base, relocated); rel.status != HookStatus::Ok) {
            return rel.status;
        }
    }

    // 3. One pool, within rel32 reach of every target. The targets sit inside one module, so an
    //    anchor at the first target reaches the rest with room to spare.
    //
    //    THE POOL IS OWNED BY THIS ATTEMPT UNTIL THE ATTEMPT SUCCEEDS. Holding it across a refusal
    //    left it PAGE_EXECUTE_READ, so a later attempt built its stubs into read-only memory and
    //    faulted -- and a refusal path that faults is worse than the failure it was refusing.
    const std::size_t needed = kSlotBytes * requests.size();
    PoolOwner pool{reserve_near(module_base + requests[0].patch.rva, needed, kRel32Reach)};
    if (pool.get() == nullptr) return HookStatus::RefusedNoNearMemory;

    // 4. Build every stub before touching the engine, so a failure here costs nothing.
    std::vector<AppliedPatch> planned;
    planned.reserve(requests.size());
    for (std::size_t i = 0; i < requests.size(); ++i) {
        const HookRequest& r = requests[i];
        const std::uintptr_t target = module_base + r.patch.rva;
        auto* slot = static_cast<std::uint8_t*>(pool.get()) + (i * kSlotBytes);

        const std::intptr_t rel = reinterpret_cast<std::intptr_t>(slot + kRelayAt) -
                                  static_cast<std::intptr_t>(target + kRelJmpSize);
        if (rel > INT32_MAX || rel < INT32_MIN) return HookStatus::RefusedNoNearMemory;

        write_abs_jmp(slot + kRelayAt, reinterpret_cast<std::uintptr_t>(r.detour));

        AppliedPatch p{};
        p.target = target;
        p.length = r.patch.relocate;
        p.slot   = slot;
        if (!src.read(r.patch.rva, p.saved, p.length)) return HookStatus::RefusedRelocationBytes;

        const Relocation relocated = relocate_prologue(r.patch, p.saved, module_base, slot + kTrampAt);
        if (relocated.status != HookStatus::Ok) return relocated.status;
        write_abs_jmp(slot + kTrampAt + relocated.length, target + p.length);
        planned.push_back(p);
    }

    DWORD ignored = 0;
    if (!VirtualProtect(pool.get(), needed, PAGE_EXECUTE_READ, &ignored)) {
        return HookStatus::RefusedProtect;
    }
    FlushInstructionCache(GetCurrentProcess(), pool.get(), needed);
    // Only once no refusal can free the pool: a trampoline handed out earlier would dangle.
    for (std::size_t i = 0; i < requests.size(); ++i) {
        *requests[i].original = static_cast<std::uint8_t*>(planned[i].slot) + kTrampAt;
    }

    // 5. Patch the engine with every other thread stopped, and refuse if any of them is standing in
    //    the bytes we would overwrite. Retried a bounded number of times: a thread that just happens
    //    to be mid-prologue will usually have moved on, and an unbounded retry is a hang.
    std::vector<HANDLE> suspended;
    bool clear = false;
    for (int attempt = 0; attempt < 3 && !clear; ++attempt) {
        suspend_others(suspended);
        clear = !any_thread_inside(suspended, planned);
        if (!clear) {
            resume_all(suspended);
            Sleep(1);
        }
    }
    if (!clear) return HookStatus::RefusedThreadInPatch;

    std::size_t patched = 0;
    HookStatus status = HookStatus::Ok;
    for (const AppliedPatch& p : planned) {
        DWORD old = 0;
        if (!VirtualProtect(reinterpret_cast<void*>(p.target), p.length, PAGE_EXECUTE_READWRITE, &old)) {
            status = HookStatus::RefusedProtect;
            break;
        }
        auto* site = reinterpret_cast<std::uint8_t*>(p.target);
        const std::int32_t rel = static_cast<std::int32_t>(
            reinterpret_cast<std::intptr_t>(static_cast<std::uint8_t*>(p.slot) + kRelayAt) -
            static_cast<std::intptr_t>(p.target + kRelJmpSize));
        site[0] = 0xE9;
        std::memcpy(site + 1, &rel, sizeof rel);
        std::memset(site + kRelJmpSize, 0xCC, p.length - kRelJmpSize);   // int3, never executed
        VirtualProtect(reinterpret_cast<void*>(p.target), p.length, old, &old);
        FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<void*>(p.target), p.length);
        ++patched;
    }

    if (status == HookStatus::Ok) {
        applied_    = std::move(planned);
        pool_ = pool.release();
    } else {
        // All or none: undo whatever landed before the failure.
        for (std::size_t i = 0; i < patched; ++i) {
            const AppliedPatch& p = planned[i];
            DWORD old = 0;
            if (VirtualProtect(reinterpret_cast<void*>(p.target), p.length, PAGE_EXECUTE_READWRITE,
                               &old)) {
                std::memcpy(reinterpret_cast<void*>(p.target), p.saved, p.length);
                VirtualProtect(reinterpret_cast<void*>(p.target), p.length, old, &old);
                FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<void*>(p.target), p.length);
            }
        }
        for (const HookRequest& r : requests) *r.original = nullptr;
    }

    resume_all(suspended);
    return status;
}

void HookSet::uninstall() {
    const bool had_hooks = !applied_.empty();
    for (const AppliedPatch& p : applied_) {
        DWORD old = 0;
        if (!VirtualProtect(reinterpret_cast<void*>(p.target), p.length, PAGE_EXECUTE_READWRITE, &old)) {
            continue;
        }
        std::memcpy(reinterpret_cast<void*>(p.target), p.saved, p.length);
        VirtualProtect(reinterpret_cast<void*>(p.target), p.length, old, &old);
        FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<void*>(p.target), p.length);
    }
    applied_.clear();
    if (had_hooks && pool_ != nullptr) {
        VirtualFree(pool_, 0, MEM_RELEASE);
        pool_ = nullptr;
    }
}

}  // namespace echo::loader
