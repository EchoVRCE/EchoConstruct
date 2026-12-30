#pragma once

// The CStackAllocator capacity sites on echovr.exe md5 caa05ee3bca2f5df0809994e93e2cc05, read from
// the pinned exe on disk. The loader checks and changes exactly these places at run time.
// maploader_host_test --verify-exe checks every byte against the exe on disk.

#include <array>
#include <cstdint>

#include <echo/distribution/kfclvl_format.hpp>

#include "hook_sites.hpp"

namespace echo::maploader::limits {

// Bytes that must hold exactly this value, and where in them a new value goes.
struct Site {
    const char*   name;
    std::uint32_t rva;
    std::uint8_t  len;
    std::uint8_t  value_at;     // offset of the rewritten field; len when nothing is rewritten
    std::uint8_t  value_bytes;  // 8 for an .rdata qword, 4 for an imm32, 0 for a guard-only site
    bool          code;         // .text: written with FlushInstructionCache
    std::array<std::uint8_t, 16> bytes;
};

// The bytes come from the hook site table; `len` restates the site's length so a table edit that
// changes it fails to compile here instead of moving a value field.
consteval Site limit_site(std::uint32_t rva, std::uint8_t len, std::uint8_t value_at, std::uint8_t value_bytes, bool code) {
    const loader::HookSite& s = loader::hook_site(rva);
    if (s.use != loader::SiteUse::EngineLimits || s.len != len || len > 16) throw "not this engine-limits site";
    Site site{s.name, s.rva, s.len, value_at, value_bytes, code, {}};
    for (std::size_t i = 0; i < len; ++i) site.bytes[i] = s.bytes[i];
    return site;
}

// .rdata qword_1416CA158: 3 MB, the per-thread "System.GlobalStack" size. Its one reader is the
// load below, and rbx carries it to both the backing Alloc and CStackAllocator::Init, so a new
// value keeps backing memory and capacity equal.
inline constexpr Site kThreadSize = limit_site(0x16CA158u, 8, 0, 8, false);
// 8 MB, "Current.PhysicsZoneStack". Read twice, both in CPhZone::Setup.
inline constexpr Site kZoneSize = limit_site(0x16CA160u, 8, 0, 8, false);

// The loads of those constants. Their disp32 must still land on the qword.
inline constexpr Site kThreadSizeLoad = limit_site(0x154865Cu, 7, 7, 0, true);
inline constexpr Site kZoneSizeLoadAlloc = limit_site(0x6A4035u, 7, 7, 0, true);
inline constexpr Site kZoneSizeLoadInit = limit_site(0x6A405Fu, 7, 7, 0, true);

// maxAllocs = 0x2000 at both Init call sites and in the count check inside Alloc. Init sizes the record array from its argument (16 x (n+1)), so
// raising the check without both arguments overflows that array: the count group moves together.
inline constexpr Site kThreadMaxAllocs = limit_site(0x15486DFu, 9, 5, 4, true);
inline constexpr Site kZoneMaxAllocs = limit_site(0x6A404Au, 9, 5, 4, true);
inline constexpr Site kAllocCountCheck = limit_site(0xD5037u, 6, 2, 4, true);
// CanAlloc tests the same count the same way. Its one caller, the TLS scratch path, falls back to the
// heap allocator when it refuses, so a stale 0x2000 here is safe but silently sends every scratch
// allocation past 0x2000 to the heap. Raised with the group, it answers exactly as Alloc does.
inline constexpr Site kCanAllocCountCheck = limit_site(0xD4977u, 6, 2, 4, true);

// Prologues of the functions the sites sit in, and of Realloc, which reads the capacity back from
// the allocator object and must still be the function that does.
inline constexpr Site kThreadInitPrologue = limit_site(0x1548480u, 12, 12, 0, true);
inline constexpr Site kZoneSetupPrologue = limit_site(0x6A3FB0u, 15, 15, 0, true);
inline constexpr Site kAllocPrologue = limit_site(0xD4FB0u, 15, 15, 0, true);
inline constexpr Site kReallocPrologue = limit_site(0xD5200u, 10, 10, 0, true);
inline constexpr Site kCanAllocPrologue = limit_site(0xD4920u, 7, 7, 0, true);

// Every site is verified before anything is written, whichever values a map asks for: one byte off
// anywhere means this is not the build the analysis was done on.
inline constexpr std::array<const Site*, 14> kSites{
    &kThreadSize,         &kZoneSize,          &kThreadSizeLoad,  &kZoneSizeLoadAlloc, &kZoneSizeLoadInit,
    &kThreadMaxAllocs,    &kZoneMaxAllocs,     &kAllocCountCheck, &kCanAllocCountCheck,
    &kThreadInitPrologue, &kZoneSetupPrologue, &kAllocPrologue,   &kReallocPrologue,   &kCanAllocPrologue};

constexpr bool rip_load_targets(const Site& load, const Site& target) {
    const std::uint32_t disp = static_cast<std::uint32_t>(load.bytes[3]) | (static_cast<std::uint32_t>(load.bytes[4]) << 8) |
                               (static_cast<std::uint32_t>(load.bytes[5]) << 16) | (static_cast<std::uint32_t>(load.bytes[6]) << 24);
    return load.len == 7 && load.rva + 7u + disp == target.rva;
}
static_assert(rip_load_targets(kThreadSizeLoad, kThreadSize));
static_assert(rip_load_targets(kZoneSizeLoadAlloc, kZoneSize));
static_assert(rip_load_targets(kZoneSizeLoadInit, kZoneSize));

// Read-only preconditions. The first holds the thread memory-context callback that creates every
// per-thread allocator (written once, in app init); the second is the scratch allocator's TLS slot
// (written when the first thread initialises). Both
// are BSS: zero until the engine gets that far.
inline constexpr std::uint32_t kRvaThreadInitCallback = 0x2098F00u;
inline constexpr std::uint32_t kRvaScratchTlsSlot = 0x2098E30u;

inline constexpr std::uint64_t kStockThreadBytes = 3ull << 20;
inline constexpr std::uint64_t kStockZoneBytes = 8ull << 20;
inline constexpr std::uint32_t kStockMaxAllocs = 0x2000u;
static_assert(kStockThreadBytes == std::uint64_t{kfclvl::kStockThreadScratchMb} << 20);
static_assert(kStockZoneBytes == std::uint64_t{kfclvl::kStockPhysicsZoneStackMb} << 20);
static_assert(kStockMaxAllocs == kfclvl::kStockStackMaxAllocs);

// The ceilings are the format's, so the editor never offers more than the loader applies. Thread
// scratch is paid once per engine thread (about 12 to 20), so 16 MB already costs a few hundred MB.
inline constexpr std::uint64_t kCeilingThreadBytes = std::uint64_t{kfclvl::kCeilingThreadScratchMb} << 20;
inline constexpr std::uint64_t kCeilingZoneBytes = std::uint64_t{kfclvl::kCeilingPhysicsZoneStackMb} << 20;
inline constexpr std::uint32_t kCeilingMaxAllocs = kfclvl::kCeilingStackMaxAllocs;

}  // namespace echo::maploader::limits
