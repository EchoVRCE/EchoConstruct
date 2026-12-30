#include "batch.hpp"

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <thread>

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#pragma comment(lib, "ws2_32.lib")

// A stand-in for echovr.exe that the runner's own tests launch. The -level name picks what it does:
//   dummy_ok    writes a good launch's log lines, opens a window and waits to be closed
//   dummy_fail  the same, plus an override-too-late failure line
//   dummy_net   connects to 192.0.2.1:778 (TEST-NET-1: never answers) and waits
//   dummy_blip  after 300 ms, tries 192.0.2.1:778 for 40 ms only, closes the socket and waits
//   dummy_child starts a second dummy as its child with -level dummy_net and waits
//   dummy_hang  writes "CL Args" only and waits
//   dummy_exit  writes "CL Args" and exits with code 3
//   dummy_refused, dummy_public, dummy_signin, dummy_unowned, dummy_mapless  the bad ends of a test start; all but the first wait
// With EVR-Runtime's dev setting on and our test start plugin in plugins\local it logs what that plugin would.

#include "../../loader/test_start/left_over.hpp"

namespace echo_play {
namespace {

namespace maploader = echo::maploader;

constexpr int kClosedForLeftOver = 4;   // a normal start that found an interrupted Play's test map

std::string narrow(const wchar_t* text) {
    std::string out;
    for (; *text != L'\0'; ++text) out += static_cast<char>(*text);
    return out;
}

LRESULT CALLBACK window_proc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam) {
    if (message == WM_PAINT) {
        PAINTSTRUCT paint;
        HDC         dc = BeginPaint(hwnd, &paint);
        HBRUSH      brush = CreateSolidBrush(RGB(40, 120, 200));
        FillRect(dc, &paint.rcPaint, brush);
        DeleteObject(brush);
        EndPaint(hwnd, &paint);
        return 0;
    }
    return DefWindowProcW(hwnd, message, wparam, lparam);
}

int wait_in_window() {
    WNDCLASSW window_class{};
    window_class.lpfnWndProc = window_proc;
    window_class.hInstance = GetModuleHandleW(nullptr);
    window_class.lpszClassName = L"echo_play_dummy_game";
    RegisterClassW(&window_class);
    // Borderless: a framed window's client cannot grow to the capture size on a display no taller than
    // it (1920x1080 leaves a 1061 client). Placed left of every display, so the grown window stays
    // off screen; PrintWindow still captures it.
    const int left_of_displays = GetSystemMetrics(SM_XVIRTUALSCREEN) - 4000;
    CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, window_class.lpszClassName, L"dummy echovr", WS_POPUP | WS_VISIBLE,
                    left_of_displays, 100, 320, 200, nullptr, nullptr, window_class.hInstance, nullptr);
    MSG message;
    while (GetMessageW(&message, nullptr, 0, 0) > 0) DispatchMessageW(&message);
    return 0;
}

void connect_to_public_address() {
    WSADATA data;
    WSAStartup(MAKEWORD(2, 2), &data);
    SOCKET      s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(778);
    inet_pton(AF_INET, "192.0.2.1", &address.sin_addr);
    connect(s, reinterpret_cast<const sockaddr*>(&address), sizeof address);   // blocks in SYN_SENT
}

void blip_to_public_address() {
    Sleep(300);
    WSADATA data;
    WSAStartup(MAKEWORD(2, 2), &data);
    SOCKET      s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    u_long      nonblocking = 1;
    ioctlsocket(s, FIONBIO, &nonblocking);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(778);
    inet_pton(AF_INET, "192.0.2.1", &address.sin_addr);
    connect(s, reinterpret_cast<const sockaddr*>(&address), sizeof address);
    Sleep(40);
    closesocket(s);
}

void start_networking_child() {
    wchar_t self[MAX_PATH];
    GetModuleFileNameW(nullptr, self, MAX_PATH);
    std::wstring        command_line = L"\"" + std::wstring(self) + L"\" -level dummy_net";
    STARTUPINFOW        startup{sizeof startup};
    PROCESS_INFORMATION info{};
    if (CreateProcessW(self, command_line.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &startup, &info)) {
        CloseHandle(info.hThread);
        CloseHandle(info.hProcess);
    }
}

// What EVR-Runtime and EchoConstructTestStart.dll do at a start: nothing without the setting and the file.
bool our_plugin_loads() {
    std::ifstream config("plugins/config.json", std::ios::binary);
    const std::string text(std::istreambuf_iterator<char>(config), {});
    return text.find("\"dev\": true") != std::string::npos && std::filesystem::exists("plugins/local/EchoConstructTestStart.dll");
}

bool started_by_play() { return GetEnvironmentVariableW(L"ECHOMAPS_TESTMAP", nullptr, 0) != 0; }

}  // namespace

bool is_dummy_game() {
    wchar_t path[MAX_PATH];
    GetModuleFileNameW(nullptr, path, MAX_PATH);
    return _wcsicmp(std::filesystem::path(path).filename().c_str(), L"echovr.exe") == 0 &&
           GetEnvironmentVariableW(L"ECHO_PLAY_DUMMY", nullptr, 0) != 0;
}

int run_dummy_game(int argc, wchar_t** argv) {
    std::string level, command_line = "CL Args:";
    for (int i = 1; i < argc; ++i) {
        command_line += " " + narrow(argv[i]);
        if (std::wstring(argv[i]) == L"-level" && i + 1 < argc) level = narrow(argv[i + 1]);
    }

    const std::filesystem::path log_dir = std::filesystem::path("..") / ".." / "_local" / "r14logs";
    std::filesystem::create_directories(log_dir);
    char name[96];
    std::snprintf(name, sizeof name, "[r14(client)]-[09-28-2026]_[12-00-00]_%lu.log", GetCurrentProcessId());
    std::ofstream log(log_dir / name, std::ios::binary);
    const auto    line = [&](const std::string& text) {
        log << "[09-28-2026] [12:00:00]: " << text << "\r\n";
        log.flush();
        Sleep(50);
    };

    line(command_line);
    char       active[64];
    const auto active_length = GetEnvironmentVariableA("ECHOMAPS_ACTIVE", active, sizeof active);
    if (active_length != 0 && active_length < sizeof active) line(std::string("ECHOMAPS_ACTIVE=") + active);
    const bool our_plugin = our_plugin_loads();
    if (our_plugin && !started_by_play() && maploader::take_left_over_test_out("plugins/echomaps/maps") != maploader::LeftOver::None)
        return kClosedForLeftOver;
    if (our_plugin && started_by_play()) {
        std::ofstream plugin("plugins/local/EchoConstructTestStart.log", std::ios::binary);
        if (level == "dummy_refused") {
            plugin << "[12:00:00] loader.offline.refused the game could not start offline, so it is closed: a byte differs\r\n";
            return 0;
        }
        plugin << "[12:00:00] loader.offline.applied 4 sites written; this game hosts the -level map\r\n";
    }
    if (level == "dummy_exit") return 3;
    if (level == "dummy_public") {
        line("[NETLOBBY] Requesting creation of a public session");
        return wait_in_window();
    }
    if (level == "dummy_mapless") {
        line("[EVR.MAPS] loader.cache.refused a0_ec_play_0.kfclvl overlay/x: cannot create C:\\x: the disk is full");
        return wait_in_window();
    }
    if (level == "dummy_unowned") {
        line("Failed entitlement check");
        return wait_in_window();
    }
    if (level == "dummy_signin") {
        line("[TCP CLIENT] serverdb host: game.example:7777 password hunter2");
        line("[LOGIN] connecting to ws://game.example/login?discordid=1&password=hunter2");
        line("[LOGIN] Log in request failed: Service unavailable");
        return wait_in_window();
    }
    if (level == "dummy_hang") return wait_in_window();
    if (level == "dummy_net") {
        std::thread(connect_to_public_address).detach();
        return wait_in_window();
    }
    if (level == "dummy_blip") {
        std::thread(blip_to_public_address).detach();
        return wait_in_window();
    }
    if (level == "dummy_child") {
        start_networking_child();
        return wait_in_window();
    }

    wchar_t root[MAX_PATH];
    if (GetEnvironmentVariableW(L"ECHOMAPS_ROOT", root, MAX_PATH) != 0) {
        std::ofstream loader(std::filesystem::path(root) / "EchoMapLoader.log", std::ios::binary | std::ios::app);
        loader << "loader.mount.result map=" << level << " rc=0 -> MERGED\r\n";
    }
    char loaded[96];
    std::snprintf(loaded, sizeof loaded, "[LEVELLOAD] Finished loading level '0x%016llX' in 12 ms",
                  static_cast<unsigned long long>(echo::rad_hash(level)));
    line("[NETGAME] NetGame switching state (from logged in, to loading global)");
    line("[NETLOBBY] Starting session (gametype 0x0, level 0x0)");
    line("[NETGAME] Loading map '0x0'");
    if (level == "dummy_fail") line("'CFoo.0x1' has already been loaded and cannot apply the package manifest.");
    line(loaded);
    line("[NETGAME] NetGame switching state (from ready for game, to in game)");
    line("[NETGAME] User OVR-ORG-1 (dummy) spawned");
    return wait_in_window();
}

}  // namespace echo_play
