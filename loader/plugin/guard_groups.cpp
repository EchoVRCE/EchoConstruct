#include "guard_groups.hpp"

#include <windows.h>

#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>

#include "echo_pin.hpp"
#include "map_loader_pins.hpp"

namespace echo::maploader {

namespace {

// What the log calls the sites players' reports are about.
const char* core_site_name(const loader::PrologueGuard& g) {
    switch (g.rva) {
        case loader::kRvaFileOpen: return "FileOpen";
        case loader::kRvaFileExists: return "FileExists";
        case loader::kRvaLevelLoad: return "CncaGameSpace::Load";
        case loader::kRvaAddManifestPackage: return "AddManifestPackage";
        case kRvaScriptFunnel: return "the script loader";
        default: return g.symbol;
    }
}

constexpr int kMaxRelayHops = 4;

// ReadProcessMemory fails instead of faulting on a page that is not readable.
bool read_live(std::uintptr_t address, void* dst, std::size_t n) {
    SIZE_T copied = 0;
    return ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<LPCVOID>(address), dst, n, &copied) && copied == n;
}

// Where a jmp rel32 or a jmp [rip+disp32] at `address` goes, or 0 when the bytes there are neither.
std::uintptr_t jump_destination(std::uintptr_t address) {
    std::uint8_t code[6]{};
    if (!read_live(address, code, sizeof code)) return 0;
    std::int32_t disp = 0;
    if (code[0] == 0xE9) {
        std::memcpy(&disp, code + 1, sizeof disp);
        return address + 5 + static_cast<std::uintptr_t>(static_cast<std::intptr_t>(disp));
    }
    if (code[0] != 0xFF || code[1] != 0x25) return 0;
    std::memcpy(&disp, code + 2, sizeof disp);
    std::uintptr_t destination = 0;
    if (!read_live(address + 6 + static_cast<std::uintptr_t>(static_cast<std::intptr_t>(disp)), &destination,
                   sizeof destination)) {
        return 0;
    }
    return destination;
}

std::string module_file_name(std::uintptr_t address) {
    HMODULE module = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(address), &module)) {
        return {};
    }
    wchar_t path[MAX_PATH]{};
    const DWORD n = GetModuleFileNameW(module, path, MAX_PATH);
    const std::wstring_view full(path, n);
    const std::wstring_view file = full.substr(full.find_last_of(L"\\/") + 1);
    const int bytes = WideCharToMultiByte(CP_UTF8, 0, file.data(), static_cast<int>(file.size()), nullptr, 0, nullptr, nullptr);
    std::string name(static_cast<std::size_t>(bytes > 0 ? bytes : 0), '\0');
    if (bytes > 0) {
        WideCharToMultiByte(CP_UTF8, 0, file.data(), static_cast<int>(file.size()), name.data(), bytes, nullptr, nullptr);
    }
    return name;
}

std::string refusal_line(const loader::ByteSource& image, const loader::GuardFailure& f) {
    char site[16];
    std::snprintf(site, sizeof site, "0x%X", static_cast<unsigned>(f.rva));
    std::array<std::uint8_t, 5> head{};
    std::string patch = "unreadable";
    if (image.read(f.rva, head.data(), head.size())) {
        patch.clear();
        for (const std::uint8_t b : head) {
            char hex[4];
            std::snprintf(hex, sizeof hex, "%02X", b);
            patch += hex;
        }
    }
    return std::string("loader.d2c.refused site=") + site + " symbol=" + f.symbol + " foreign_patch=" + patch +
           "; the level-scoped overrides (D2c) are off, the core hooks are unaffected";
}

}  // namespace

GuardGroups verify_guard_groups(const loader::ByteSource& image) {
    GuardGroups groups;
    groups.core = loader::verify_prologues(image, groups.failures, kMapLoaderGuards);
    std::vector<loader::GuardFailure> d2c_failures;
    groups.d2c = loader::verify_prologues(image, d2c_failures, kD2cGuards);
    for (const loader::GuardFailure& f : d2c_failures) groups.d2c_refusals.push_back(refusal_line(image, f));
    groups.failures.insert(groups.failures.end(), d2c_failures.begin(), d2c_failures.end());
#ifdef EMK2_MUTANT_ONE_GUARD_GROUP
    groups.core = groups.core && groups.d2c;
#endif
    return groups;
}

std::string detour_owner(std::uintptr_t landing) {
#ifdef EMK2_MUTANT_NO_RELAY_FOLLOW
    (void)&jump_destination;
    (void)kMaxRelayHops;
    const std::string name = module_file_name(landing);
    return name.empty() ? "unmapped memory" : name;
#else
    std::uintptr_t at = landing;
    for (int hop = 0; at != 0; ++hop) {
        if (std::string name = module_file_name(at); !name.empty()) return name;
        if (hop == kMaxRelayHops) break;
        at = jump_destination(at);
    }
    return "code in no loaded module";
#endif
}

std::string loaded_late_refusal(const loader::ByteSource& image, std::uintptr_t image_base, std::string_view early_advice) {
    std::string detoured;
    for (const loader::PrologueGuard& g : kMapLoaderGuards) {
        std::array<std::uint8_t, loader::kPrologueBytes> actual{};
        if (!image.read(g.rva, actual.data(), actual.size())) return {};
        if (actual == g.expected) continue;
        const std::uintptr_t landing = loader::foreign_detour_target(image_base, g.rva, actual, g.expected);
        if (landing == 0) return {};
        if (!detoured.empty()) detoured += ", ";
        detoured += std::string(core_site_name(g)) + " by " + detour_owner(landing);
    }
    if (detoured.empty()) return {};
    return "loader.install.refused RefusedLoadedLate: already detoured: " + detoured +
           ". " + std::string(early_advice) + "; nothing was patched, the game runs stock";
}

}  // namespace echo::maploader
