// The C interface between EvrMapLoader.dll (loader/plugin/evr_entry.cpp) and the program that hosts it, EVR-Runtime
// or EchoConstruct's own test launch. EVR-Runtime keeps a copy of this header (runtime/src/maps/evr_map_loader_abi.h),
// so any change to the struct raises EVR_MAP_LOADER_ABI and has to be made there too.
#pragma once

#include <cstdint>

extern "C" {

#define EVR_MAP_LOADER_ABI 2u

// One line of the loader's log, UTF-8. level: 1 info, 2 warning. Called on any thread; must not throw.
typedef void (*EvrMapLoaderLogFn)(int level, const char* line);

// Whether an installed map may take the place of the stock level `level`, asked on the engine thread each time that
// level is about to load: 1 loads the map, 0 the stock level. It may block for a moment. Must not throw.
typedef int (*EvrMapLoaderAllowFn)(std::uint64_t level);

struct EvrMapLoaderHost {
    std::uint32_t       size;        // sizeof(EvrMapLoaderHost)
    std::uint32_t       abi;         // EVR_MAP_LOADER_ABI
    std::uintptr_t      image_base;  // where echovr.exe is loaded
    const wchar_t*      root;        // the folder that holds maps\ and cache\, no trailing slash; read during the call only
    int                 testmap;     // 1: a test launch, if the command line also has -offline, -region and -level. Only
                                     // maps\.testmap is read, and no map loads until the game has started offline
    EvrMapLoaderLogFn   log;         // may be null
    EvrMapLoaderAllowFn allow;       // may be null: every installed map loads
};

// Call once, at boot, before any other code patches the game. 1: the maps are indexed and the hooks are in.
// 0: nothing was patched and the game runs stock; the log says why.
typedef int (*EvrMapLoaderStartFn)(const EvrMapLoaderHost* host);

// The loader's release version, e.g. "0.3.0".
typedef const char* (*EvrMapLoaderVersionFn)();
}
