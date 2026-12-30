#pragma once

// The game's script step that opens a web page puts the link into a Windows command line as it is. A map can give the
// link to the game's own scripts too, so while a map's level is loaded the loader opens the link itself, and only an
// https link (script_host::is_link). A refused link doesn't open; the script goes on as if it had.

#include <atomic>
#include <cstdint>
#include <string>

#include "log_sink.hpp"
#include "map_loader_pins.hpp"

namespace echo::maploader {

class MapLoader;

// Set before HookSet::install arms the detour; the install writes `original`.
struct LinkHook {
    FnOpenLink       original = nullptr;
    const MapLoader* loader = nullptr;
    LogSink          log;
    std::atomic<int> refused{0};
};
extern LinkHook g_link;

std::int64_t __fastcall h_OpenLink(void* thread);

// Hands a checked link to Windows, without a command line. At most one page a second.
void open_in_windows_browser(const std::string& link);

}  // namespace echo::maploader
