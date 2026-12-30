// EchoConstructTestStart.dll: lets the editor's Play start the installed game offline on the -level map. EVR-Runtime loads
// it from plugins\local and calls EvrPluginStart before the game's own code runs. Every other start is left alone, except
// one that finds an interrupted Play's test map: EVR-Runtime has read the maps folder by then, so the map is deleted and
// the game closed before it can go online with it.

#include <windows.h>

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string_view>
#include <utility>

#include <echo/distribution/nevr_layout.hpp>

#include "command_line.hpp"
#include "left_over.hpp"
#include "offline_launch.hpp"

#pragma comment(lib, "user32.lib")

namespace {

using namespace echo::maploader;

HMODULE       g_module = nullptr;
std::ofstream g_log;

void log_line(std::string_view line) { g_log << line << std::endl; }   // flushed: the game may be closed right after it

// The variable is set for this one start only, and the unmodified game refuses a line with -offline.
bool started_by_play() {
    wchar_t value[2]{};
    return GetEnvironmentVariableW(echo::nevr_layout::kTestMapEnvVar.data(), value, 2) == 1 && value[0] == L'1' &&
           offline_launch_requested() && !has_switch(GetCommandLineW(), L"-server");
}

void open_log() {
    wchar_t     dll[MAX_PATH]{};
    const DWORD length = GetModuleFileNameW(g_module, dll, MAX_PATH);
    if (length > 0 && length < MAX_PATH) g_log.open(std::filesystem::path(dll).replace_extension(L".log"), std::ios::trunc);
}

bool arm() {
    open_log();
    if (arm_offline_launch(reinterpret_cast<std::uintptr_t>(GetModuleHandleW(nullptr)), log_line)) return true;
    log_line("loader.offline.refused the game could not start offline, so it is closed: this is another version of the game, "
             "or another program has changed it");
    return false;
}

void end_interrupted_test() {
    wchar_t     exe[MAX_PATH]{};
    const DWORD length = GetModuleFileNameW(nullptr, exe, MAX_PATH);
    if (length == 0 || length >= MAX_PATH) return;
    const LeftOver left = take_left_over_test_out(std::filesystem::path(exe).parent_path() / L"plugins" / L"echomaps" / L"maps");
    if (left == LeftOver::None) return;
    MessageBoxW(nullptr,
                left == LeftOver::TakenOut
                    ? L"The last map test from EchoConstruct was interrupted, and its test map was still in the game. It is out now.\n\n"
                      L"Echo VR closes. Please start it again."
                    : L"The last map test from EchoConstruct was interrupted, and its test map is still in the game.\n\n"
                      L"Echo VR closes. Start EchoConstruct once, which takes the map out, then start Echo VR again.",
                L"Echo VR", MB_OK | MB_ICONINFORMATION | MB_SETFOREGROUND | MB_TOPMOST);
    TerminateProcess(GetCurrentProcess(), 0);
}

}  // namespace

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        g_module = module;
        DisableThreadLibraryCalls(module);
    }
    return TRUE;
}

extern "C" __declspec(dllexport) int EvrPluginStart() {
    static bool started = false;
    if (std::exchange(started, true)) return 0;
    if (!started_by_play()) {
        try {
            end_interrupted_test();
        } catch (...) {
        }
        return 0;
    }
    bool armed = false;
    try {
        armed = arm();
    } catch (...) {
    }
    // The line names a region: online, the game would ask the server for a public session.
    if (!armed) TerminateProcess(GetCurrentProcess(), 0);
    return 0;
}
