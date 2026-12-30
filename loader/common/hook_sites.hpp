#pragma once

// Every byte of echovr.exe the map loader depends on: the prologues it hooks or calls, the -offline patch
// sites, and the stack allocator sites. This is the one table. The loader's guard tables are compile-time
// projections of it (prologue_guard(), the testmap and engine-limits sites), and the editor's Play check
// reads the same bytes from the exe on disk, so a patched exe passes exactly when the loader would accept it.
//
// Valid for one build: echovr.exe md5 caa05ee3bca2f5df0809994e93e2cc05, image base 0x140000000. The bytes
// were read from that exe and are re-checked against it by maploader_host_test --verify-exe.
// These addresses stay in the source: at run time the loader hooks, checks and calls exactly these places.

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>
#include <vector>

namespace echo::loader {

inline constexpr char          kPinnedExeMd5[] = "caa05ee3bca2f5df0809994e93e2cc05";
inline constexpr std::uint64_t kPinnedImageBase = 0x140000000ull;
// The PE TimeDateStamp -testmap requires before it touches its switch sites.
inline constexpr std::uint32_t kPinnedTimeDateStamp = 0x6452DFF6u;
inline constexpr std::size_t   kPrologueBytes = 20;

class ByteSource {
public:
    virtual ~ByteSource() = default;
    virtual bool read(std::uint32_t rva, std::uint8_t* dst, std::size_t n) const = 0;
};

// What a site serves, which is what stops working when it differs.
enum class SiteUse : std::uint8_t {
    MapLoader,     // the loader verifies all of these before installing any hook; one off and it patches nothing
    TestLaunch,    // -testmap: its switch registration and the -offline patch
    TestPresses,   // ECHO_TESTMAP_PRESS, test harnesses only
    EngineLimits,  // the stack allocator sizes a map may raise
};

struct HookSite {
    SiteUse       use;
    std::uint32_t rva;
    const char*   name;
    std::uint8_t  len;
    std::array<std::uint8_t, kPrologueBytes> bytes;
    // The -offline sites also accept rlay.dll's patch, which the loader then leaves in place.
    bool                                     has_patched = false;
    std::array<std::uint8_t, kPrologueBytes> patched{};
};

inline constexpr std::array<HookSite, 33> kHookSites{{
    // The mount's sites (HOOK_LOADER_DESIGN.md 10.7).
    {SiteUse::MapLoader, 0xE15E0u, "file-open", 20,    // FileOpen (CreateFileW wrapper)
     {{0x40, 0x53, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x48, 0x81, 0xEC, 0x40, 0x0A, 0x00, 0x00, 0x4D, 0x8B, 0xE8, 0x49}}},
    {SiteUse::MapLoader, 0xE0CD0u, "file-exists", 20,    // FileExists (GetFileAttributesW)
     {{0x48, 0x81, 0xEC, 0x28, 0x04, 0x00, 0x00, 0x41, 0xB8, 0x00, 0x02, 0x00, 0x00, 0x48, 0x8D, 0x54, 0x24, 0x20, 0xE8, 0xD9}}},
    {SiteUse::MapLoader, 0x4FE050u, "level-load", 20,   // CncaGameSpace::Load (trigger gate)
     {{0x48, 0x8B, 0xC4, 0x48, 0x89, 0x58, 0x08, 0x48, 0x89, 0x70, 0x10, 0x48, 0x89, 0x78, 0x18, 0x55, 0x41, 0x54, 0x41, 0x55}}},
    {SiteUse::MapLoader, 0xFA1680u, "add-package", 20,   // AddManifestPackage TLS trampoline
     {{0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x74, 0x24, 0x10, 0x57, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x8B, 0xF9, 0x49, 0x8B}}},
    // The plugin's script LoadLibrary funnel and the D2c level-scoped override sites.
    {SiteUse::MapLoader, 0xEB0F0u, "script-library-load", 20,
     {{0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x74, 0x24, 0x10, 0x57, 0x48, 0x81, 0xEC, 0xA0, 0x04, 0x00, 0x00, 0x41, 0x8B}}},
    {SiteUse::MapLoader, 0xFA1FE0u, "index-lookup", 20,
     {{0x48, 0x89, 0x5C, 0x24, 0x08, 0x4C, 0x89, 0x44, 0x24, 0x18, 0x48, 0x89, 0x54, 0x24, 0x10, 0x56, 0x57, 0x41, 0x56, 0x48}}},
    {SiteUse::MapLoader, 0xFA3410u, "index-read", 20,
     {{0x48, 0x89, 0x5C, 0x24, 0x18, 0x48, 0x89, 0x6C, 0x24, 0x20, 0x56, 0x57, 0x41, 0x56, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x8B}}},
    {SiteUse::MapLoader, 0xFA344Au, "index-read-inner", 20,
     {{0x48, 0x8B, 0x2D, 0x67, 0xF6, 0x0F, 0x01, 0x48, 0x8B, 0x7C, 0x24, 0x40, 0x48, 0x8B, 0x5B, 0x08, 0x48, 0x8D, 0x75, 0x50}}},
    {SiteUse::MapLoader, 0x4EAC60u, "level-request", 20,
     {{0x48, 0x8B, 0xC4, 0x48, 0x89, 0x58, 0x10, 0x44, 0x89, 0x40, 0x18, 0x55, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56}}},
    {SiteUse::MapLoader, 0x515E40u, "level-unload", 20,
     {{0x48, 0x89, 0x4C, 0x24, 0x08, 0x53, 0x55, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57, 0x48, 0x83, 0xEC}}},
    {SiteUse::MapLoader, 0x4B4340u, "config-find", 20,
     {{0x48, 0x83, 0xEC, 0x08, 0x4C, 0x8B, 0x1D, 0x7D, 0x3F, 0xBF, 0x01, 0x4D, 0x85, 0xDB, 0x74, 0x64, 0x4D, 0x8B, 0x43, 0x70}}},
    // The script step that opens a web page.
    {SiteUse::MapLoader, 0x1079E90u, "open-link", 20,
     {{0x48, 0x89, 0x5C, 0x24, 0x10, 0x48, 0x89, 0x7C, 0x24, 0x18, 0x41, 0x56, 0x48, 0x81, 0xEC, 0x20, 0x04, 0x00, 0x00, 0x48}}},

    // -testmap: the two calls that register the switch, and rlay's -offline sites (EchoReplay-publish
    // src/bootstrap/offlinepatch_facts.h, byte for byte).
    {SiteUse::TestLaunch, 0xD31B0u, "argument-syntax", 20,
     {{0x48, 0x89, 0x5C, 0x24, 0x18, 0x48, 0x89, 0x6C, 0x24, 0x20, 0x56, 0x57, 0x41, 0x56, 0x48, 0x83, 0xEC, 0x30, 0x49, 0x8B}}},
    {SiteUse::TestLaunch, 0xD30D0u, "argument-help", 20,
     {{0x48, 0x89, 0x5C, 0x24, 0x10, 0x56, 0x48, 0x83, 0xEC, 0x30, 0x49, 0x8B, 0xF0, 0x4C, 0x8B, 0xD2, 0x48, 0x8B, 0xD9, 0x41}}},
    {SiteUse::TestLaunch, 0xFDE0Eu, "boot-offline-match", 5, {{0xE8, 0x5D, 0xFC, 0xFF, 0xFF}}, true, {{0xE8, 0xCD, 0x02, 0x00, 0x00}}},
    {SiteUse::TestLaunch, 0x17F0B1u, "offline-host-branch", 2, {{0x74, 0x0A}}, true, {{0x75, 0x0A}}},
    {SiteUse::TestLaunch, 0x1AC83Eu, "login-failure-skip", 6, {{0x0F, 0x85, 0x91, 0x00, 0x00, 0x00}}, true,
     {{0xE9, 0x92, 0x00, 0x00, 0x00, 0x00}}},
    {SiteUse::TestLaunch, 0xA7C685u, "tutorial-redirect", 5, {{0xE8, 0x26, 0x18, 0x68, 0xFF}}, true, {{0xE8, 0xD6, 0x17, 0x68, 0xFF}}},

    {SiteUse::TestPresses, 0x7269F0u, "button-press", 20,
     {{0x48, 0x89, 0x5C, 0x24, 0x10, 0x48, 0x89, 0x74, 0x24, 0x18, 0x55, 0x57, 0x41, 0x56, 0x48, 0x8D, 0x6C, 0x24, 0xB9, 0x48}}},

    // CStackAllocator capacity (our notes 1.6): the .rdata sizes, their loads, the
    // maxAllocs immediates, and the prologues of the functions they sit in.
    {SiteUse::EngineLimits, 0x16CA158u, "thread-memory-size", 8, {{0x00, 0x00, 0x30, 0x00, 0x00, 0x00, 0x00, 0x00}}},
    {SiteUse::EngineLimits, 0x16CA160u, "physics-memory-size", 8, {{0x00, 0x00, 0x80, 0x00, 0x00, 0x00, 0x00, 0x00}}},
    {SiteUse::EngineLimits, 0x154865Cu, "thread-memory-use", 7, {{0x48, 0x8B, 0x1D, 0xF5, 0x1A, 0x18, 0x00}}},
    {SiteUse::EngineLimits, 0x6A4035u, "physics-memory-use-1", 7, {{0x48, 0x8B, 0x15, 0x24, 0x61, 0x02, 0x01}}},
    {SiteUse::EngineLimits, 0x6A405Fu, "physics-memory-use-2", 7, {{0x48, 0x8B, 0x15, 0xFA, 0x60, 0x02, 0x01}}},
    {SiteUse::EngineLimits, 0x15486DFu, "thread-memory-count", 9,
     {{0x48, 0xC7, 0x44, 0x24, 0x30, 0x00, 0x20, 0x00, 0x00}}},
    {SiteUse::EngineLimits, 0x6A404Au, "physics-memory-count", 9,
     {{0x48, 0xC7, 0x44, 0x24, 0x30, 0x00, 0x20, 0x00, 0x00}}},
    {SiteUse::EngineLimits, 0xD5037u, "memory-take-limit", 6, {{0x48, 0x3D, 0x00, 0x20, 0x00, 0x00}}},
    {SiteUse::EngineLimits, 0xD4977u, "memory-ask-limit", 6, {{0x48, 0x3D, 0x00, 0x20, 0x00, 0x00}}},
    {SiteUse::EngineLimits, 0x1548480u, "thread-memory-setup", 12,
     {{0x48, 0x89, 0x5C, 0x24, 0x08, 0x55, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55}}},
    {SiteUse::EngineLimits, 0x6A3FB0u, "physics-memory-setup", 15,
     {{0x48, 0x8B, 0xC4, 0x48, 0x89, 0x58, 0x08, 0x48, 0x89, 0x68, 0x10, 0x48, 0x89, 0x70, 0x18}}},
    {SiteUse::EngineLimits, 0xD4FB0u, "memory-take", 15,
     {{0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x74, 0x24, 0x10, 0x57, 0x48, 0x83, 0xEC, 0x30}}},
    {SiteUse::EngineLimits, 0xD5200u, "memory-release", 10, {{0x48, 0x89, 0x5C, 0x24, 0x08, 0x57, 0x48, 0x83, 0xEC, 0x20}}},
    {SiteUse::EngineLimits, 0xD4920u, "memory-ask", 7, {{0x4C, 0x8B, 0x59, 0x40, 0x4C, 0x8B, 0xC2}}},
}};

consteval bool hook_sites_are_distinct() {
    for (std::size_t i = 0; i < kHookSites.size(); ++i) {
        if (kHookSites[i].len == 0 || kHookSites[i].len > kPrologueBytes) return false;
        for (std::size_t j = i + 1; j < kHookSites.size(); ++j) {
            if (kHookSites[i].rva == kHookSites[j].rva) return false;
        }
    }
    return true;
}
static_assert(hook_sites_are_distinct());

// A typo'd rva fails to compile rather than producing a guard nobody pinned.
consteval const HookSite& hook_site(std::uint32_t rva) {
    for (const HookSite& s : kHookSites) {
        if (s.rva == rva) return s;
    }
    throw "no hook site at this rva";
}

constexpr std::string_view site_use_effect(SiteUse use) {
    switch (use) {
    case SiteUse::MapLoader: return "custom maps will not load: the loader patches nothing and the game runs stock";
    case SiteUse::TestLaunch: return "Test play (-testmap) will be refused";
    case SiteUse::TestPresses: return "scripted test presses will be off";
    case SiteUse::EngineLimits: return "maps that raise the engine's memory limits will get the stock limits";
    }
    return {};
}

struct SiteDifference {
    const HookSite* site{};
    bool            unreadable{};
    std::size_t     offset{};    // first differing byte; meaningless when unreadable
    std::uint8_t    expected{};
    std::uint8_t    actual{};
};

// Each site whose bytes are neither the pinned ones nor, where it has them, the accepted patch.
inline std::vector<SiteDifference> differing_sites(const ByteSource& exe, std::span<const HookSite> sites = kHookSites) {
    std::vector<SiteDifference> out;
    for (const HookSite& s : sites) {
        std::array<std::uint8_t, kPrologueBytes> live{};
        if (!exe.read(s.rva, live.data(), s.len)) {
            out.push_back(SiteDifference{&s, true});
            continue;
        }
        std::size_t first = s.len;
        for (std::size_t i = 0; i < s.len && first == s.len; ++i) {
            if (live[i] != s.bytes[i]) first = i;
        }
        if (first == s.len) continue;
        bool patched = s.has_patched;
        for (std::size_t i = 0; i < s.len && patched; ++i) patched = live[i] == s.patched[i];
        if (!patched) out.push_back(SiteDifference{&s, false, first, s.bytes[first], live[first]});
    }
    return out;
}

}  // namespace echo::loader
