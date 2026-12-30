// EvrMapLoader.dll: the loader hosted through evr_host.h, without nevr. Nothing happens on LoadLibrary; all the work
// is in EvrMapLoaderStart.
//
// Test map mode needs both the host's request in the struct and a command line that asks for the offline start, as the
// editor's Play writes it. The host's request alone may come from a variable left behind on a player's PC.

#include <windows.h>

#include <cstddef>
#include <string>
#include <string_view>

#include "evr_host.h"
#include "loader_host.hpp"
#include "offline_launch.hpp"

namespace {

using namespace echo::maploader;

static_assert(sizeof(EvrMapLoaderHost) == 48 && offsetof(EvrMapLoaderHost, root) == 16 &&
                  offsetof(EvrMapLoaderHost, testmap) == 24 && offsetof(EvrMapLoaderHost, allow) == 40,
              "the interface's layout changed: raise EVR_MAP_LOADER_ABI");

bool g_started = false;

bool start(const EvrMapLoaderHost& in) {
    LoaderHost host;
    if (in.log != nullptr) {
        host.host_log = [log = in.log](int level, std::string_view line) {
            try {
                log(level, std::string(line).c_str());
            } catch (...) {
            }
        };
    }
    const auto warn = [&](std::string_view line) {
        if (host.host_log) host.host_log(kHostLogWarning, line);
        return false;
    };
    if (g_started) return warn("loader.start.refused the map loader was already started in this process");
    if (in.image_base == 0) return warn("loader.start.refused no game image was given; nothing is patched");
    host.root = in.root != nullptr ? without_trailing_slash(in.root) : std::wstring();
    if (host.root.empty()) return warn("loader.root.refused no root folder was given; no map is loaded and nothing is patched");

    host.testmap = in.testmap == 1 && offline_launch_requested();
    if (in.testmap == 1 && !host.testmap) {
        warn("loader.testmap.ignored test mode is on, but the game was not started with -offline, -region and -level; "
             "this is a normal start and no test map is loaded");
    }
    host.offline_launch = host.testmap;
    host.image_base = in.image_base;
    host.description = "host=evr abi=" + std::to_string(EVR_MAP_LOADER_ABI) + " version=" ECHO_VERSION;
    host.early_advice = "The map loader must start before any other code patches the game";
    if (in.allow != nullptr) {
        // Offline there is no server whose rules a replaced level could break, so only then is the host not asked.
        host.allow = [allow = in.allow](std::uint64_t level) {
            if (offline_launch_applied()) return true;
            try {
                return allow(level) != 0;
            } catch (...) {
                return false;
            }
        };
    }
    g_started = true;
    return start_loader(host);
}

}  // namespace

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) DisableThreadLibraryCalls(module);
    return TRUE;
}

extern "C" __declspec(dllexport) int EvrMapLoaderStart(const EvrMapLoaderHost* host) {
    // Nothing past `abi` can be trusted in a struct of another version, its log pointer included.
    if (host == nullptr || host->size != sizeof(EvrMapLoaderHost) || host->abi != EVR_MAP_LOADER_ABI) {
        OutputDebugStringA("[EvrMapLoader] refused: the host uses another version of the interface; nothing is patched\n");
        return 0;
    }
    try {
        return start(*host) ? 1 : 0;
    } catch (...) {
        return 0;
    }
}

extern "C" __declspec(dllexport) const char* EvrMapLoaderVersion() { return ECHO_VERSION; }
