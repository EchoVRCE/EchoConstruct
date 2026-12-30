#pragma once
// Where EchoConstruct lives under the nEVR root (%LOCALAPPDATA%\nevr\echovr; ADR 0012). Shared by the
// in-game plugin and the editor, so both resolve the same loader root.
#include <cwctype>
#include <string>
#include <string_view>

namespace echo::nevr_layout {

inline constexpr std::wstring_view kRootUnderLocalAppData = L"nevr\\echovr";
inline constexpr std::wstring_view kPluginsDir = L"plugins";
inline constexpr std::wstring_view kNevrContentDir = L"content";   // nevr_root::kContent: nevr reads every folder in it as a content pack
inline constexpr std::wstring_view kLoaderRootUnderNevrRoot = L"echomaps";
// The old root: inside content\ nevr refused it (no_content_json) and, beside a real pack, both (several_packs).
inline constexpr std::wstring_view kOldLoaderRootUnderNevrRoot = L"content\\echomaps";
inline constexpr std::wstring_view kLogsDir = L"logs";                         // nevr-<UTC start>.jsonl per run
inline constexpr std::wstring_view kBackupDir = L"backup";
inline constexpr std::wstring_view kPackagesDir = L"runtime-packages";
inline constexpr std::wstring_view kStateDir = L"state";
inline constexpr std::wstring_view kMapsIndexFile = L"index.json";              // §3.4, editor-written
inline constexpr std::wstring_view kStoreDir = L"store\\sha256";                // reserved (CDN later)
inline constexpr std::string_view  kLocalMapIdPrefix = "local.";               // map_id = "local." + name
inline constexpr std::string_view  kPluginEntryName = "EchoMapLoader";      // config.yaml name; file = name + ".dll"
inline constexpr std::wstring_view kTestMapEnvVar = L"ECHOMAPS_TESTMAP";   // "1": index only maps\.testmap
inline constexpr unsigned          kPluginApiBuilt = 8;                     // == NEVR_PLUGIN_API_VERSION (vendored)
inline constexpr unsigned          kPluginApiMin = 6;                       // ctx->log and plugin_id

// True when a path relative to the nevr root is content\ or below it.
constexpr bool inside_content_dir(std::wstring_view under_nevr_root) {
    if (under_nevr_root.size() < kNevrContentDir.size()) return false;
    for (std::size_t i = 0; i < kNevrContentDir.size(); ++i) {
        const wchar_t c = under_nevr_root[i];
        if ((c >= L'A' && c <= L'Z' ? static_cast<wchar_t>(c - L'A' + L'a') : c) != kNevrContentDir[i]) return false;
    }
    const std::size_t end = kNevrContentDir.size();
    return under_nevr_root.size() == end || under_nevr_root[end] == L'\\' || under_nevr_root[end] == L'/';
}
static_assert(!inside_content_dir(kLoaderRootUnderNevrRoot), "nevr reads every folder of content\\ as a content pack");
static_assert(inside_content_dir(kOldLoaderRootUnderNevrRoot) && !inside_content_dir(L"contents\\x"));

// <X>\plugins\<file>.dll -> <X>; anything else -> empty.
inline std::wstring nevr_root_from_plugin_dll(std::wstring_view dll) {
    const std::size_t file = dll.find_last_of(L"\\/");
    if (file == std::wstring_view::npos) return {};
    const std::wstring_view dir = dll.substr(0, file);
    const std::size_t parent = dir.find_last_of(L"\\/");
    if (parent == std::wstring_view::npos) return {};
    const std::wstring_view name = dir.substr(parent + 1);
    if (name.size() != kPluginsDir.size()) return {};
    for (std::size_t i = 0; i < name.size(); ++i) {
        if (std::towlower(name[i]) != kPluginsDir[i]) return {};
    }
    return std::wstring(dir.substr(0, parent));
}

// <X>\plugins\<file>.dll -> <X>\echomaps; anything else -> empty.
inline std::wstring loader_root_from_plugin_dll(std::wstring_view dll) {
    const std::wstring nevr_root = nevr_root_from_plugin_dll(dll);
    return nevr_root.empty() ? std::wstring() : nevr_root + L"\\" + std::wstring(kLoaderRootUnderNevrRoot);
}

}  // namespace echo::nevr_layout
