#include "link_hook.hpp"

#include <windows.h>

#include <objbase.h>
#include <shellapi.h>

#include <chrono>
#include <thread>

#include "../script-host/link.hpp"
#include "map_loader.hpp"


namespace echo::maploader {

LinkHook g_link;

namespace {

constexpr int  kMostLogLines = 10;   // a script may try again every frame
constexpr auto kBetweenPages = std::chrono::seconds(1);

// Loaded here and not with the loader: shell32 brings user32 along, which a server without a screen never loads.
void open_page(const std::wstring& page) {
    const HMODULE shell = LoadLibraryExW(L"shell32.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    const HMODULE ole = LoadLibraryExW(L"ole32.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!shell || !ole) return;
    const auto execute = reinterpret_cast<decltype(&ShellExecuteExW)>(GetProcAddress(shell, "ShellExecuteExW"));
    const auto begin_com = reinterpret_cast<decltype(&CoInitializeEx)>(GetProcAddress(ole, "CoInitializeEx"));
    const auto end_com = reinterpret_cast<decltype(&CoUninitialize)>(GetProcAddress(ole, "CoUninitialize"));
    if (!execute || !begin_com || !end_com) return;
    const HRESULT com = begin_com(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    SHELLEXECUTEINFOW info{};
    info.cbSize = sizeof info;
    info.fMask = SEE_MASK_NOASYNC | SEE_MASK_FLAG_NO_UI;   // this thread ends right after
    info.lpVerb = L"open";
    info.lpFile = page.c_str();
    info.nShow = SW_SHOWNORMAL;
    execute(&info);
    if (SUCCEEDED(com)) end_com();
}

}  // namespace

void open_in_windows_browser(const std::string& link) {
    using Clock = std::chrono::steady_clock;
    static std::atomic<Clock::duration> next{Clock::duration::min()};   // a script could open one every frame
    const Clock::duration now = Clock::now().time_since_epoch();
    Clock::duration due = next.load();
    if (now < due || !next.compare_exchange_strong(due, now + kBetweenPages)) return;
    try {
        // Windows may take a second to find the browser, and it needs COM: neither belongs on the game's thread.
        std::thread(open_page, std::wstring(link.begin(), link.end())).detach();
    } catch (...) {   // no thread, no page
    }
}

std::int64_t __fastcall h_OpenLink(void* thread) {
    if (g_link.loader->map_level_loaded() && !script_host::open_instead_of_game(thread) &&
        g_link.refused.fetch_add(1) < kMostLogLines) {
        try {
            g_link.log("loader.link REFUSED: a script wanted to open something that isn't an https link");
        } catch (...) {   // it stays closed without the line
        }
    }
    return g_link.original(thread);
}

}  // namespace echo::maploader
