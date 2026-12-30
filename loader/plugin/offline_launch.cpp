#include "offline_launch.hpp"

#include <windows.h>

#include <atomic>
#include <cstddef>
#include <cstdio>
#include <string>
#include <utility>
#include <vector>

#include "command_line.hpp"
#include "echo_hook.hpp"
#include "engine_limits.hpp"
#include "hook_sites.hpp"
#include "vtable_slot.hpp"

namespace echo::maploader {
namespace {

using FnBuildArgSyntax = void(__fastcall*)(void* game, void* syntax);
using FnCliApply = std::int64_t(__fastcall*)(std::uint8_t* game);
using FnAddArgSyntax = void(__fastcall*)(void* syntax, const char* name, std::uint64_t min_values, std::uint64_t max_values,
                                         int flags);
using FnAddArgHelpString = void(__fastcall*)(void* syntax, const char* name, const char* help);

// Set once, before the slots point at the hooks.
std::uintptr_t    g_base = 0;
LogSink           g_log;
bool              g_windowed = false;
FnBuildArgSyntax  o_BuildArgSyntax = nullptr;
FnCliApply        o_CliApply = nullptr;
std::atomic<bool> g_cli_applied{false};
std::atomic<bool> g_offline{false};

std::vector<loader::HookSite> launch_sites() {
    std::vector<loader::HookSite> sites;
    for (const loader::HookSite& site : loader::kHookSites) {
        if (site.use == loader::SiteUse::TestLaunch) sites.push_back(site);
    }
    return sites;
}

void** game_slot(std::uintptr_t base, std::size_t index) { return reinterpret_cast<void**>(base + kRvaGameVtable) + index; }

bool pinned_build(const loader::ByteSource& image) {
    IMAGE_DOS_HEADER dos{};
    DWORD            timestamp = 0;
    if (!image.read(0, reinterpret_cast<std::uint8_t*>(&dos), sizeof dos) || dos.e_magic != IMAGE_DOS_SIGNATURE) return false;
    const auto at = static_cast<std::uint32_t>(dos.e_lfanew) + offsetof(IMAGE_NT_HEADERS64, FileHeader.TimeDateStamp);
    return image.read(static_cast<std::uint32_t>(at), reinterpret_cast<std::uint8_t*>(&timestamp), sizeof timestamp) &&
           timestamp == loader::kPinnedTimeDateStamp;
}

std::string describe(const loader::SiteDifference& d) {
    char text[160];
    if (d.unreadable) {
        std::snprintf(text, sizeof text, "%s @ rva 0x%X is unreadable", d.site->name, d.site->rva);
    } else {
        std::snprintf(text, sizeof text, "%s @ rva 0x%X: byte %zu expected 0x%02X, found 0x%02X", d.site->name, d.site->rva,
                      d.offset, d.expected, d.actual);
    }
    return text;
}

// Nothing the hooks do for themselves may unwind into the engine.
template <class Body>
void contained(Body&& body) noexcept {
    try {
        body();
    } catch (...) {
    }
}

void __fastcall h_BuildArgSyntax(void* game, void* syntax) {
    o_BuildArgSyntax(game, syntax);
    const auto add = reinterpret_cast<FnAddArgSyntax>(g_base + kRvaAddArgSyntax);
    const auto help = reinterpret_cast<FnAddArgHelpString>(g_base + kRvaAddArgHelpString);
    add(syntax, "-offline", 0, 0, 0);
    help(syntax, "-offline", "[EchoConstruct] Test the -level map: this game hosts it, no servers");
    add(syntax, "-windowed", 0, 0, 0);
    help(syntax, "-windowed", "[EchoConstruct] Run in a desktop window, without a headset");
    contained([] { g_log("loader.offline.args registered -offline and -windowed"); });
}

void refuse(const std::string& why) {
    g_log("loader.offline.refused the game could not start offline, so it is closed: " + why);
}

void write_offline_sites() {
    const loader::LiveModuleBytes live(g_base);
    limits::Plan                  plan;
    for (const loader::HookSite& site : launch_sites()) {
        if (!loader::differing_sites(live, {&site, 1}).empty()) {
            refuse(std::string(site.name) + " changed since the start and nothing was written");
            return;
        }
        if (!site.has_patched) continue;
        plan.writes.push_back({site.rva, {site.patched.begin(), site.patched.begin() + site.len},
                               {site.bytes.begin(), site.bytes.begin() + site.len}, true, site.name});
    }
    std::string              error;
    std::vector<std::string> warnings;
    const bool               written = limits::apply(plan, g_base, error, warnings);
    g_offline = written;
    for (const std::string& line : warnings) g_log(line);
    if (written) {
        g_log("loader.offline.applied " + std::to_string(plan.writes.size()) + " sites written; this game hosts the -level map");
    } else {
        refuse(error);
    }
}

// CLI.APPLY runs once, on the main thread. It returns 0 only from its last block, every switch applied;
// a line its parser rejects returns non-zero at once and applies nothing, -level included.
std::int64_t __fastcall h_CliApply(std::uint8_t* game) {
    if (g_cli_applied.exchange(true)) return o_CliApply(game);
    if (g_windowed && game != nullptr) *reinterpret_cast<std::uint64_t*>(game + kGameFlagsOff) |= kNotInVrBit;
    const std::int64_t result = o_CliApply(game);
    contained([&] {
        if (result == 0) {
            write_offline_sites();
        } else {
            refuse("the engine rejected the command line (CLI.APPLY returned " + std::to_string(result) + ")");
        }
    });
    // Left running, the game would ask the server for a public session. ExitProcess can hang on the engine's own threads.
    if (!g_offline) TerminateProcess(GetCurrentProcess(), 0);
    return result;
}

}  // namespace

bool verify_offline_launch(std::uintptr_t image_base, const LogSink& log) {
    const loader::LiveModuleBytes live(image_base);
    if (!pinned_build(live)) {
        log("loader.offline.refused this is not the echovr.exe build the offline start was made for; nothing was patched");
        return false;
    }
    const std::vector<loader::HookSite> sites = launch_sites();
    const auto                          differing = loader::differing_sites(live, sites);
    for (const loader::SiteDifference& d : differing) log("loader.offline.refused " + describe(d));
    const bool slots = slot_holds(game_slot(image_base, kSlotBuildArgSyntax), image_base + kRvaBuildArgSyntax, "argument syntax", log) &&
                       slot_holds(game_slot(image_base, kSlotCliApply), image_base + kRvaCliApply, "CLI.APPLY", log);
    return differing.empty() && slots;
}

bool arm_offline_launch(std::uintptr_t image_base, LogSink log) {
    if (!verify_offline_launch(image_base, log)) return false;
    g_base = image_base;
    g_log = std::move(log);
    g_windowed = has_switch(GetCommandLineW(), L"-windowed");
    o_BuildArgSyntax = reinterpret_cast<FnBuildArgSyntax>(image_base + kRvaBuildArgSyntax);
    o_CliApply = reinterpret_cast<FnCliApply>(image_base + kRvaCliApply);

    void** const syntax_slot = game_slot(image_base, kSlotBuildArgSyntax);
    if (!store_slot(syntax_slot, reinterpret_cast<void*>(&h_BuildArgSyntax), "argument syntax", g_log)) return false;
    if (!store_slot(game_slot(image_base, kSlotCliApply), reinterpret_cast<void*>(&h_CliApply), "CLI.APPLY", g_log)) {
        store_slot(syntax_slot, reinterpret_cast<void*>(o_BuildArgSyntax), "argument syntax", g_log);
        return false;
    }
    g_log(std::string("loader.offline.armed the game starts offline into the -level map") + (g_windowed ? ", in a window" : ""));
    return true;
}

bool offline_launch_requested() {
    const std::wstring line = GetCommandLineW();
    return has_switch(line, L"-offline") && has_switch(line, L"-region") && has_switch(line, L"-level");
}

bool offline_launch_applied() noexcept { return g_offline; }

}  // namespace echo::maploader
