#pragma once

// The plugin's hook sites on echovr.exe md5 caa05ee3bca2f5df0809994e93e2cc05: the three the mount
// core already pins (echo_pin.hpp) plus the script LoadLibrary funnel.

#include <array>
#include <cstdint>

#include <windows.h>

#include "echo_pin.hpp"
#include "prologue_guards.hpp"

namespace echo::maploader {

// The script library load (name, main_arg, call_main, try_get_module_handle): converts `name` from UTF-8 into a
// 512-wchar buffer, LoadLibraryW, then RadPluginMain. CScriptResource calls it with
// "<exe dir>/scripts/%016llx.dll".
inline constexpr std::uint32_t kRvaScriptFunnel = 0xEB0F0u;

inline constexpr loader::PrologueGuard kScriptFunnelGuard = loader::prologue_guard(kRvaScriptFunnel, true);

inline constexpr loader::PinnedPatch kScriptFunnelPatch{
    kRvaScriptFunnel, 5, "script-library-load", {{0, 5, 10, 11, 18, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF}}};

// The script step that opens a web page (link_hook.hpp): it takes the script's thread.
inline constexpr std::uint32_t kRvaOpenLink = 0x1079E90u;
inline constexpr loader::PrologueGuard kOpenLinkGuard = loader::prologue_guard(kRvaOpenLink, true);
inline constexpr loader::PinnedPatch kOpenLinkPatch{
    kRvaOpenLink, 5, "open-link", {{0, 5, 10, 12, 19, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF}}};
using FnOpenLink = std::int64_t(__fastcall*)(void* thread);

inline constexpr std::array<loader::PrologueGuard, 6> kMapLoaderGuards{
    loader::kPrologueGuards[0], loader::kPrologueGuards[1], loader::kPrologueGuards[2],
    loader::kPrologueGuards[3], kScriptFunnelGuard, kOpenLinkGuard};

using FnLoadScript = HMODULE(__fastcall*)(const char* name, std::int64_t main_arg, int call_main,
                                          int try_get_module_handle);

// -- D2c: level-scoped overrides ------------------
// Values from our notes: section D [P0] and section F [P0b]. They are data only: nothing below is
// armed or verified at runtime until P2a adds kD2cGuards to its install. The host test's --verify-exe
// checks every guard, and every origin return site, against the pinned binary on disk.

// The resource index lookup behind every resident-map miss. HOOK (hot).
inline constexpr std::uint32_t kRvaIndexLookup = 0xFA1FE0u;
inline constexpr loader::PrologueGuard kIndexLookupGuard = loader::prologue_guard(kRvaIndexLookup, true);
inline constexpr loader::PinnedPatch kIndexLookupPatch{
    kRvaIndexLookup, 5, "index-lookup", {{0, 5, 10, 15, 16, 17, 19, 0xFF, 0xFF, 0xFF}}};
using FnIndexLookup = std::uint32_t(__fastcall*)(void* rm, std::uint64_t type, std::uint64_t name, std::uint64_t a4,
                                                 std::uint64_t a5, void* a6_res, std::uint64_t a7_index, void* a8_desc);

// "Is (type, name) resident": translates the type, takes R+80 shared, binary-searches
// the resident map. CALL only; never while R+80 is held by us.
inline constexpr std::uint32_t kRvaIsResident = 0xFA3410u;
inline constexpr loader::PrologueGuard kIsResidentGuard = loader::prologue_guard(kRvaIsResident, false);
struct ResKey {
    std::uint64_t type;
    std::uint64_t name;
};
using FnIsResident = int(__fastcall*)(const ResKey* key);

// The resource manager R. Its only load in the resident check is the guard that pins both the global's
// address (the load's displacement must lead to kRvaResourceManager) and the lock offset.
inline constexpr std::uint32_t kRvaResourceManager = 0x20A2AB8u;
inline constexpr std::uint32_t kRvaIsResidentLoadsR = 0xFA344Au;
inline constexpr std::uint32_t kRvaIsResidentLoadsRNext = 0xFA3451u;   // RIP base of the disp32 at +3
inline constexpr loader::PrologueGuard kResourceManagerLoadGuard = loader::prologue_guard(kRvaIsResidentLoadsR, false);
inline constexpr std::uint32_t kRmLockOffset = 0x50;        // SRWLOCK
inline constexpr std::uint32_t kRmRowsOffset = 16;          // 24-byte rows {class, name, res*}
inline constexpr std::uint32_t kRmRowCountOffset = 64;
inline constexpr std::uint32_t kRmDirtyOffset = 72;         // bit 0: rows unsorted, the resident check does not sort
inline constexpr std::uint32_t kRmRowStride = 24;

// The one level-request funnel: records who asked for a level. HOOK (cold).
// (world, req, nowait); the level hash is *(u64*)req.
inline constexpr std::uint32_t kRvaLevelRequest = 0x4EAC60u;
inline constexpr loader::PrologueGuard kLevelRequestGuard = loader::prologue_guard(kRvaLevelRequest, true);
inline constexpr loader::PinnedPatch kLevelRequestPatch{
    kRvaLevelRequest, 7, "level-request", {{0, 3, 7, 11, 12, 13, 14, 16, 18, 0xFF}}};
using FnLevelRequest = std::uint64_t(__fastcall*)(void* world, void* req, std::uint64_t nowait);

// The gamespace unload. HOOK (cold). Returns 0, or an error after it may already have logged "Unloading level". The session withdraws only
// after the original returns 0. rcx is the same pointer h_LevelLoad sees as `space` at
// every call site, so bindings are keyed by pointer identity.
inline constexpr std::uint32_t kRvaGsUnload = 0x515E40u;
inline constexpr loader::PrologueGuard kGsUnloadGuard = loader::prologue_guard(kRvaGsUnload, true);
inline constexpr loader::PinnedPatch kGsUnloadPatch{
    kRvaGsUnload, 5, "level-unload", {{0, 5, 6, 7, 8, 9, 11, 13, 15, 17}}};
using FnGsUnload = std::uint32_t(__fastcall*)(void* gs);

// The JsonConfig registry: null until the first CJsonConfigCS loads and again after
// the last one unloads. Sorted 16-byte {key, entry*} at +64, count at +112. First registrant of a
// key wins; later registrations only bump the entry's refcount.
inline constexpr std::uint32_t kRvaJsonRegistry = 0x20A82C8u;
inline constexpr std::uint32_t kRvaJsonConfigFindRegistryLoad = 0x4B4344u;   // its load of the registry
inline constexpr std::uint32_t kJsonRegistryMapOffset = 64;
inline constexpr std::uint32_t kJsonRegistryCountOffset = 112;

// The JsonConfig registry lookup: key (u64, compared SIGNED) -> entry* or 0. No lock.
// CALL for the probe (P2a); HOOK for config redirects (P5L). The steal covers the RIP-relative
// load of the registry, which the installer re-emits against kRvaJsonRegistry (the pin's
// rip_load_at / rip_target_rva). The whole function is 0x7B bytes with no other RIP-relative operand
// and no call.
inline constexpr std::uint32_t kRvaJsonConfigFind = 0x4B4340u;
inline constexpr loader::PrologueGuard kJsonConfigFindGuard = loader::prologue_guard(kRvaJsonConfigFind, true);
inline constexpr loader::PinnedPatch kJsonConfigFindPatch{
    kRvaJsonConfigFind, 11, "config-find", {{0, 4, 11, 14, 16, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF}},
    static_cast<std::uint8_t>(kRvaJsonConfigFindRegistryLoad - kRvaJsonConfigFind), kRvaJsonRegistry};
using FnJsonConfigFind = void*(__fastcall*)(std::uint64_t key);

// Every D2c site P2a verifies before arming anything (HookSet stays all-or-nothing).
inline constexpr std::array<loader::PrologueGuard, 6> kD2cGuards{
    kIndexLookupGuard, kIsResidentGuard, kResourceManagerLoadGuard, kLevelRequestGuard, kGsUnloadGuard,
    kJsonConfigFindGuard};

}  // namespace echo::maploader
