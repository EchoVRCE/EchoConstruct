#pragma once

// The loader's whole view of the process that hosts it, built by the DLL's one entry file: evr_entry.cpp from
// evr_host.h's struct (EvrMapLoader.dll), nevr_entry.cpp from nevr's NevrGameContext (EchoMapLoader.dll).

#include <cstdint>
#include <functional>
#include <string>
#include <string_view>

#include <echo/distribution/nevr_layout.hpp>

namespace echo::maploader {

struct LoaderHost {
    std::uintptr_t image_base = 0;   // echovr.exe's base
    std::wstring   root;             // the loader root (LROOT, or %ECHOMAPS_ROOT%); empty: load nothing
    bool           testmap = false;  // a test launch: index only maps\.testmap
    bool           offline_launch = false;   // start the game offline ourselves (offline_launch.hpp); nevr does its own
    std::string    description;      // appended to the loader.attach line, e.g. "host=nevr nevr_api=8 ctx_size=96"
    std::string    early_advice;     // for the loaded-late refusal: how to start sooner; one sentence, no full stop
    std::function<void(int level, std::string_view line)> host_log;   // may be empty
    std::function<bool(std::uint64_t level)> allow;   // may a map replace this stock level now; empty: always
};

// Host log levels, numbered as nevr's NevrLogLevel and evr_host.h.
inline constexpr int kHostLogInfo = 1;
inline constexpr int kHostLogWarning = 2;

// A line whose first token names a refusal, an error or a late write is a warning; the rest are info.
inline int host_log_level(std::string_view line) {
    const std::string_view token = line.substr(0, line.find(' '));
    for (const std::string_view marker : {".refused", ".error", ".late"}) {
        if (token.find(marker) != std::string_view::npos) return kHostLogWarning;
    }
    return kHostLogInfo;
}

inline std::wstring without_trailing_slash(std::wstring path) {
    while (!path.empty() && (path.back() == L'\\' || path.back() == L'/')) path.pop_back();
    return path;
}

// %ECHOMAPS_ROOT% (the launch-batch runner, self-tests) wins; otherwise the root sits beside the
// plugins folder the DLL was loaded from, or is empty when it was not loaded from one.
inline std::wstring choose_loader_root(std::wstring_view env_root, std::wstring_view own_dll) {
    return without_trailing_slash(env_root.empty() ? nevr_layout::loader_root_from_plugin_dll(own_dll) : std::wstring(env_root));
}

inline bool testmap_from_env(std::wstring_view value) { return value == L"1"; }

// Indexes the maps and arms the hooks. False: nothing was patched and the game runs stock.
bool start_loader(const LoaderHost& host);

// One line into the loader's log (and the host's), for host events such as a level change.
void log_loader_line(std::string_view line);

}  // namespace echo::maploader
