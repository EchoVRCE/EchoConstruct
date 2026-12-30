// EchoMapLoader.dll as a nevr-runtime plugin (plugin API v8). The only file in loader/ that names
// nevr: it turns the host's NevrGameContext into a LoaderHost. A native merge into nevr replaces this
// file with a runtime-module shim.
//
// DllMain does nothing but remember the module: nevr calls NevrPluginInitEx on the boot thread, in
// its early pass, and all the work happens there. There is deliberately no NevrPluginShutdown: the
// host keeps a plugin without it loaded for the whole process, so our detours never outlive our code.

#include <windows.h>

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>

#include <nevr/plugin_interface.h>

#include <echo/distribution/kfclvl_format.hpp>
#include <echo/distribution/nevr_layout.hpp>

#include "loader_host.hpp"

static_assert(NEVR_PLUGIN_API_VERSION == echo::nevr_layout::kPluginApiBuilt,
              "the vendored plugin_interface.h and nevr_layout::kPluginApiBuilt disagree");

namespace {

using namespace echo;

HMODULE     g_self = nullptr;
const char* g_plugin_id = nullptr;
NevrLogFn   g_nevr_log = nullptr;

constexpr std::uint32_t version_part(std::string_view version, int index) {
    std::uint32_t value = 0;
    for (const char c : version) {
        if (c == '.') {
            if (index-- == 0) return value;
            value = 0;
        } else {
            value = value * 10 + static_cast<std::uint32_t>(c - '0');
        }
    }
    return index == 0 ? value : 0;
}
constexpr std::string_view kRelease = ECHO_VERSION;
static_assert(version_part("0.1.13", 0) == 0 && version_part("0.1.13", 1) == 1 && version_part("0.1.13", 2) == 13);

template <class Member>
bool covers(const NevrGameContext* ctx, std::size_t offset) {
    return ctx->ctx_size >= offset + sizeof(Member);
}

void nevr_log(int level, std::string_view line) {
    if (g_nevr_log == nullptr) return;
    const std::string text(line);
    g_nevr_log(g_plugin_id, static_cast<std::uint32_t>(level), text.c_str(), nullptr, 0);
}

std::wstring env_w(std::wstring_view name) {
    const std::wstring key(name);
    std::wstring value(1024, L'\0');
    const DWORD n = GetEnvironmentVariableW(key.c_str(), value.data(), static_cast<DWORD>(value.size()));
    value.resize(n < value.size() ? n : 0);
    return value;
}

std::wstring own_path() {
    std::wstring path(32768, L'\0');
    const DWORD length = GetModuleFileNameW(g_self, path.data(), static_cast<DWORD>(path.size()));
    path.resize(length < path.size() ? length : 0);
    return path;
}

std::string narrow(const std::wstring& w) {
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    std::string out(static_cast<std::size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), out.data(), n, nullptr, nullptr);
    return out;
}

void init(const NevrGameContext* ctx) {
    if (covers<NevrLogFn>(ctx, offsetof(NevrGameContext, log))) {
        g_plugin_id = ctx->plugin_id;
        g_nevr_log = ctx->log;
    }
    maploader::LoaderHost host;
    host.image_base = ctx->base_addr;
    const std::wstring dll = own_path();
    const std::wstring env_root = env_w(kfclvl::kRootEnvVar);
    host.root = maploader::choose_loader_root(env_root, dll);
    host.testmap = maploader::testmap_from_env(env_w(nevr_layout::kTestMapEnvVar));
    host.description = "host=nevr nevr_api=" + std::to_string(NEVR_PLUGIN_API_VERSION) +
                       " ctx_size=" + std::to_string(ctx->ctx_size);
    host.early_advice = "EchoMapLoader must load before those hooks go in: give its plugins entry in nevr's config.yaml the "
                        "line `early: true` (the Echo VR launcher rewrites config.yaml without it)";
    if (g_nevr_log != nullptr) host.host_log = nevr_log;
    if (host.root.empty()) {
        nevr_log(maploader::kHostLogWarning, "loader.root.refused EchoMapLoader.dll (" + narrow(dll) +
                                                 ") is not under a nevr plugins folder; no map is loaded and nothing is patched");
        return;
    }
    if (env_root.empty()) {
        const std::wstring old_root = nevr_layout::nevr_root_from_plugin_dll(dll) + L"\\" + std::wstring(nevr_layout::kOldLoaderRootUnderNevrRoot);
        const DWORD attributes = GetFileAttributesW(old_root.c_str());
        if (attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
            nevr_log(maploader::kHostLogWarning, "loader.root.old " + narrow(old_root) +
                                                     " still exists: nevr reads it as a content pack and refuses every content pack. "
                                                     "Run EchoConstruct's nevr step to move its maps to " + narrow(host.root));
        }
    }
    maploader::start_loader(host);
}

}  // namespace

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(module);
        g_self = module;
    }
    return TRUE;
}

extern "C" __declspec(dllexport) NevrPluginInfo NevrPluginGetInfo() {
    return {"EchoMapLoader", "EchoConstruct map loader (.kfclvl), loader API 2", version_part(kRelease, 0),
            version_part(kRelease, 1), version_part(kRelease, 2)};
}

extern "C" __declspec(dllexport) std::uint32_t NevrPluginGetApiVersion() { return NEVR_PLUGIN_API_VERSION; }

extern "C" __declspec(dllexport) std::uint32_t NevrPluginGetCapabilities() {
    return NEVR_PLUGIN_CAP_ALTERS_GAMEPLAY | NEVR_PLUGIN_CAP_ALTERS_RULES | NEVR_PLUGIN_CAP_HOOKS_ENGINE;
}

// Always 0: a loader that cannot start logs why and the game runs stock; it never fails the load.
extern "C" __declspec(dllexport) int NevrPluginInitEx(const NevrGameContext* ctx, const char*) {
    if (ctx == nullptr) return 0;
    try {
        init(ctx);
    } catch (...) {
    }
    return 0;
}

// nevr before the Nvr -> Nevr rename (6.16.x, still the stable channel) resolves only the Nvr* names and
// would skip the plugin; newer hosts take the Nevr* name first, so both spellings name one entry point.
#pragma comment(linker, "/EXPORT:NvrPluginGetInfo=NevrPluginGetInfo")
#pragma comment(linker, "/EXPORT:NvrPluginGetApiVersion=NevrPluginGetApiVersion")
#pragma comment(linker, "/EXPORT:NvrPluginGetCapabilities=NevrPluginGetCapabilities")
#pragma comment(linker, "/EXPORT:NvrPluginInitEx=NevrPluginInitEx")
#pragma comment(linker, "/EXPORT:NvrPluginOnGameStateChange=NevrPluginOnGameStateChange")

// Evidence for the active-map cross-check only: which level the host says the game holds.
extern "C" __declspec(dllexport) void NevrPluginOnGameStateChange(const NevrGameContext* ctx, std::uint32_t old_state,
                                                                  std::uint32_t new_state) {
    if (ctx == nullptr || !covers<const char*>(ctx, offsetof(NevrGameContext, level_name))) return;
    try {
        char symbol[24];
        std::snprintf(symbol, sizeof symbol, "%016llx", static_cast<unsigned long long>(ctx->level_symbol));
        echo::maploader::log_loader_line(std::string("loader.nevr.level name=") +
                                         (ctx->level_name != nullptr ? ctx->level_name : "(unresolved)") +
                                         " symbol=" + symbol + " state=" + std::to_string(old_state) + "->" +
                                         std::to_string(new_state));
    } catch (...) {
    }
}
