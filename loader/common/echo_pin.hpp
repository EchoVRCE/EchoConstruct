#pragma once

// Every constant the loader patches, calls or reads, and the evidence each one rests on.
//
// EVERYTHING HERE IS VALID FOR ONE BUILD ONLY: echovr.exe md5 caa05ee3bca2f5df0809994e93e2cc05,
// image base 0x140000000. The prologue guard (prologue_guards.hpp) is what enforces that at runtime, and this header must never be acted on without it.
// These addresses stay in the source: at run time the loader hooks, checks and calls exactly these places.

#include <array>
#include <cstddef>
#include <cstdint>

#include "prologue_guards.hpp"

namespace echo::loader {

// Each of the four is a BeginAddress in the pinned image's
// PE64 exception directory (67,917 entries) while rva+1 is not, so each is a real function entry.
inline constexpr std::uint32_t kRvaFileOpen           = 0xE15E0u;   // HOOK
inline constexpr std::uint32_t kRvaFileExists         = 0xE0CD0u;   // HOOK
inline constexpr std::uint32_t kRvaLevelLoad          = 0x4FE050u;  // HOOK (gate)
inline constexpr std::uint32_t kRvaAddManifestPackage = 0xFA1680u;  // CALL
// The cpackagemanifest aggregator singleton. Measured to live in the BSS tail of .data, so it is ZERO
// until the engine's own setup has run.
// That is why the mount gates on it being non-null rather than treating it as always valid.
inline constexpr std::uint32_t kRvaAggregator         = 0x20A2AB8u;

// How many bytes of each hooked prologue the installer relocates into its trampoline.
//
// These are pinned per target rather than computed by a length disassembler, because the guard
// above already pins the exact 20 bytes at each site: a decoder would be re-deriving at runtime
// what the guard has already refused to accept any deviation from. Each length below was verified
// against the pinned image to be
//   (a) an instruction boundary,
//   (b) >= 5, so the site takes a rel32 jmp,
//   (c) <= kPrologueBytes, so every relocated byte is a byte the guard covers, and
//   (d) free of branches, and free of RIP-relative operands except the one load a pin declares in
//       `rip_load_at` (relocated by the installer, see echo_hook.hpp), so the rest is position
//       independent.
inline constexpr std::uint8_t kNoRipLoad = 0xFF;

struct PinnedPatch {
    std::uint32_t rva;
    std::size_t   relocate;
    const char*   symbol;
    // Every instruction boundary inside the guarded window, terminated by 0xFF. This is what makes
    // (a) checkable without shipping a length decoder: the installer refuses a relocation length
    // that is not one of these. It is not defensive -- a length that splits an instruction leaves a
    // dangling prefix that can still balance the stack and return the right value while silently
    // clobbering a callee-saved register, which a synthetic host cannot see and the engine would.
    std::array<std::uint8_t, 10> boundaries;
    // The one stolen RIP-relative load, by offset, and the RVA its
    // displacement must resolve to. kNoRipLoad: the stolen bytes hold no RIP-relative operand.
    std::uint8_t  rip_load_at = kNoRipLoad;
    std::uint32_t rip_target_rva = 0;
};

// The boundaries below were read from the pinned image.
inline constexpr PinnedPatch kFileOpenPatch{
    kRvaFileOpen, 5, "file-open",
    {{0, 2, 3, 5, 7, 9, 16, 19, 0xFF, 0xFF}}};
inline constexpr PinnedPatch kFileExistsPatch{
    kRvaFileExists, 7, "file-exists",
    {{0, 7, 13, 18, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF}}};
inline constexpr PinnedPatch kLevelLoadPatch{
    kRvaLevelLoad, 7, "level-load",
    {{0, 3, 7, 11, 15, 16, 18, 20, 0xFF, 0xFF}}};

// True when `n` bytes of this prologue end exactly on an instruction boundary.
inline constexpr bool is_pinned_boundary(const PinnedPatch& p, std::size_t n) noexcept {
    for (std::uint8_t b : p.boundaries) {
        if (b == 0xFF) break;
        if (b == n) return true;
    }
    return false;
}

// ── the static raycast, for S6's ray arm ─────────────────────────────────────────────────────────
//
// CncaGame::StaticRaycast. It is VIRTUAL (it appears at the same slot in three
// vtables and has ZERO direct callers), so there is no call site to copy and no global to read the
// instance from -- which is why the probe hooks it: the hook is what supplies a live CncaGame*.
//
// PROTOTYPE, MEASURED FROM THE PINNED IMAGE, not taken from a document:
//   rcx = this      -- reads this+0x1F50 (loaded-space array) and this+0x1F80 (count)
//   rdx = const CRay*   -- the ONLY reads are [rdx+0x00] (16 B) and [rdx+0x10] (8 B): 24 bytes, and
//                          nothing beyond, so a 24-byte ray is the whole contract
//   r8  = SBVHHit* out  -- written at +0x00/+0x10/+0x20/+0x30 (16 B each) and a dword at +0x40 = 68 B
//   r9  = void** out    -- zeroed on entry, receives the space that produced the nearest hit
//   eax = 0 or 1        -- r12 is xor'd to 0 and set to 1 only on the accept path
// The nearest-hit register xmm12 is seeded with 0x7F7FFFFF (FLT_MAX) and compared against the float
// at hitlocal+0x10, so SBVHHit's `t` is at offset 0x10.
inline constexpr std::uint32_t kRvaStaticRaycast = 0x5133B0u;   // HOOK

inline constexpr std::size_t kRayBytes = 24;   // float o[3]; float d[3];
inline constexpr std::size_t kHitBytes = 68;   // opaque; t is the float at +0x10
inline constexpr std::size_t kHitTOffset = 0x10;

using FnStaticRaycast = std::int32_t(__fastcall*)(void* self, const void* ray, void* out_hit,
                                                  void** out_space);

// Derived by this packet from the pinned image (the S4 table covers only the four mount RVAs).
// Same rules as every other entry: 7 is an instruction boundary, >= 5, <= kPrologueBytes, and the
// relocated bytes hold no RIP-relative operand and no branch.
//   4C 8B DC              mov  r11, rsp
//   49 89 53 10           mov  [r11+0x10], rdx     <- a home-slot spill; when this runs from the
//                                                     trampoline it lands in the detour's own shadow
//                                                     space, which the x64 ABI reserves for it
inline constexpr PrologueGuard kRaycastGuard{
    kRvaStaticRaycast, "raycast", true,
    {{0x4C, 0x8B, 0xDC, 0x49, 0x89, 0x53, 0x10, 0x55, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56,
      0x41, 0x57, 0x49, 0x8D, 0x6B}}};

inline constexpr PinnedPatch kStaticRaycastPatch{
    kRvaStaticRaycast, 7, "raycast",
    {{0, 3, 7, 8, 9, 11, 13, 15, 17, 0xFF}}};

// AddManifestPackage, with its
// argument count unchanged: under-supplying a stack argument would read our own frame as the
// engine's, and the RE is the only source for the arity.
using FnAddManifestPackage = std::int64_t(__fastcall*)(void* aggregator, std::uint64_t pkg_name_hash,
                                                       std::uint64_t a3, void* a4, void* a5, void* a6);

// FileOpen and FileExists take a NARROW path. Measured in FileExists, which widens
// it into a stack buffer of 0x200 wide characters before the GetFileAttributesW below it. FileExists is `BOOL(char*)`, FileOpen
// `__int64(const void*, int, HANDLE*)`, and FileOpen has exactly two callers, both package IO.
//
// All three are declared with four register arguments even though the RE records one, three and
// three. Passing rdx/r8/r9 through untouched costs nothing; dropping a register argument the callee
// reads would corrupt it silently, and the RE arity is single-sourced. Four is the most a register
// can carry, so only a fifth stack argument would still be at risk -- and the prior loader shipped
// these same three hooks with the RE arity and was proven in-engine, which bounds that risk.
using FnFileOpen   = std::int64_t(__fastcall*)(const char* path, std::int32_t mode, void* out, void* a4);
using FnFileExists = std::int64_t(__fastcall*)(const char* path, void* a2, void* a3, void* a4);

// The level-load trigger gate.
//   __int64 __fastcall (void* a1, uint64_t levelHash, void* a3)
// ARGUMENT 2 IS THE LEVEL NAME HASH. That is not a convenience: an UNGATED merge attempted during
// the offline-social LOBBY phase corrupts the manifest index for the next level and hard-AVs inside
// cpackagemanifest. The prior loader recorded that as a proven in-engine crash whose fix was the
// level-match gate itself, so "mount on the first fire" is not an available simplification.
using FnLevelLoad = std::int64_t(__fastcall*)(void* a1, std::uint64_t level_hash, void* a3, void* a4);

// The engine formats a package name hash as "%016llx" -- lowercase, no prefix, no separators.
// HOOK_LOADER_DESIGN.md 10.9 records this from the redirect firing in-engine for
// `manifests/5fe7fd08b3eedf8f` and `packages/5fe7fd08b3eedf8f_0`.
inline constexpr std::size_t kPackageHashChars = 16;

// The two stock boot package manifests (HOOK_LOADER_DESIGN.md 10.2/10.4). The redirect must never
// claim either of them: shadowing a stock manifest would replace the data root rather than add to it.
inline constexpr std::uint64_t kStockPackageManifest     = 0x2b47aab238f60515ull;
inline constexpr std::uint64_t kStockPackageManifestPlat = 0x48037dc70b0ecab2ull;

}  // namespace echo::loader
