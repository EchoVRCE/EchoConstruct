#pragma once

// The inline-hook installer.
//
// WHY THIS IS NOT MinHook. third_party/pins.tsv pins minhook v1.3.3 to F0-Loader and it is not
// vendored. MinHook decodes whatever prologue it finds with HDE64 and relocates however many bytes
// that yields -- which may reach past the 20 bytes the S4 guard covers, so the guard would no longer
// describe every byte moved. Here the relocation length is a pinned constant per target (echo_pin.hpp),
// proven to be an instruction boundary inside the guarded window, and install() refuses if it is not.
// That is a tighter coupling to the guard than a general decoder can offer, and it adds no dependency.
// See the report for the pin to use instead if this trade is rejected.
//
// EVERY FAILURE IS A REFUSAL, AND NO REFUSAL IS PARTIAL. Either all requested hooks are installed or
// none are: an engine with the redirect hooks live but the trigger missing would mount nothing and
// look exactly like a clean run. An empty request list is itself a refusal -- a plan that installs
// nothing must never report success.

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

#include "echo_pin.hpp"
#include "prologue_guard.hpp"

namespace echo::loader {

enum class HookStatus {
    Ok = 0,
    RefusedEmptyRequests,    // nothing asked for -- an empty plan is not a satisfied plan
    RefusedEmptyGuardTable,  // a guard over zero entries accepts everything; that is not a guard
    RefusedGuardMismatch,    // a guarded prologue did not match the pinned build
    RefusedRelocationRange,  // pinned relocation length is < 5 or beyond the guarded window
    RefusedRelocationSplit,  // it would end mid-instruction, leaving a dangling prefix
    RefusedRelocationBytes,  // the bytes to relocate are not the bytes the guard table pins
    RefusedRelocationRipForm,   // the declared RIP-relative load is not a form the installer re-emits
    RefusedRelocationRipTarget, // its displacement does not resolve to the pinned target
    RefusedNoNearMemory,     // no trampoline within rel32 reach of the target
    RefusedProtect,          // the patch site could not be made writable
    RefusedThreadInPatch,    // another thread is executing inside the bytes we would overwrite
    RefusedAlreadyInstalled, // this set is already live; installing again would double-patch
};

const char* hook_status_name(HookStatus) noexcept;

struct HookRequest {
    PinnedPatch patch;
    void*       detour{};
    void**      original{};   // receives the trampoline; the detour calls through it
};

// The trampoline's copy of a pinned prologue: the stolen bytes as they are, except the one RIP-relative
// load the pin declares (rip_load_at), which is re-emitted position independent:
//   mov r64,[rip+disp32]   ->   mov r64,imm64(target) ; mov r64,[r64]
// Accepted: REX.W 8B /r with mod=00 rm=101 (REX.X and REX.B clear), destination not rsp/rbp/r12/r13,
// whose [reg] forms need a SIB byte or a displacement. The target, computed from the stolen
// displacement, must equal module_base + rip_target_rva. `out` holds kMaxRelocatedBytes.
struct Relocation {
    HookStatus  status{};
    std::size_t length{};
};
inline constexpr std::size_t kRipLoadBytes = 7;
inline constexpr std::size_t kMaxRelocatedBytes = kPrologueBytes + 6;   // 7-byte load -> 13 bytes
Relocation relocate_prologue(const PinnedPatch& pin, const std::uint8_t* stolen, std::uintptr_t module_base,
                             std::uint8_t* out) noexcept;

struct AppliedPatch {
    std::uintptr_t target{};
    std::size_t    length{};
    std::uint8_t   saved[kPrologueBytes]{};
    void*          slot{};
};

// True when `rip` is strictly inside the bytes a patch overwrites. The first byte is safe: a thread
// parked exactly at the entry has not read the instruction yet and will read the new jmp.
bool rip_in_patch(std::uintptr_t rip, std::uintptr_t target, std::size_t length) noexcept;

// Reserves `bytes` of RW memory whose whole extent lies within `max_displacement` of `anchor`, so a
// rel32 from the anchor can reach it. Returns nullptr when no such region exists.
void* reserve_near(std::uintptr_t anchor, std::size_t bytes, std::uintptr_t max_displacement) noexcept;

// Serves prologue bytes out of the module as the loader mapped it, so the guard compares what will
// actually be patched. Faults are reported as unreadable, never as a match.
class LiveModuleBytes final : public ByteSource {
public:
    explicit LiveModuleBytes(std::uintptr_t base) noexcept : base_(base) {}
    bool read(std::uint32_t rva, std::uint8_t* dst, std::size_t n) const override;

private:
    std::uintptr_t base_;
};

class HookSet {
public:
    HookSet() = default;
    ~HookSet();
    HookSet(const HookSet&)            = delete;
    HookSet& operator=(const HookSet&) = delete;

    // Verifies `guards` against `src`, then installs every request or none of them.
    // `failures` receives the guard failures when the status is RefusedGuardMismatch.
    HookStatus install(std::uintptr_t module_base, std::span<const HookRequest> requests,
                       const ByteSource& src, std::span<const PrologueGuard> guards,
                       std::vector<GuardFailure>& failures);

    // Restores every patched site. Safe to call when nothing was installed.
    void uninstall();

    std::span<const AppliedPatch> applied() const noexcept { return applied_; }

    // The reach a rel32 displacement gives, minus the largest patch we emit.
    static constexpr std::uintptr_t kRel32Reach = 0x7FFF0000ull;

private:
    std::vector<AppliedPatch> applied_;
    // Reserved by the install that succeeded, released with the hooks it serves.
    void*                     pool_{};
};

}  // namespace echo::loader
