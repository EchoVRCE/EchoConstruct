#include <echo/distribution/play.hpp>
#include <echo/foundation/primitives.hpp>

#include <algorithm>
#include <atomic>
#include <charconv>
#include <cstdio>
#include <cstring>
#include <cwctype>
#include <fstream>
#include <map>
#include <mutex>
#include <set>
#include <system_error>
#include <thread>
#include <utility>

#include <echo/distribution/game_maps.hpp>
#include <echo/distribution/kfclvl_format.hpp>
#include <echo/distribution/level_family.hpp>
#include <echo/distribution/nevr_layout.hpp>
#include <echo/distribution/play_test_files.hpp>
#include <echo/distribution/stock_index.hpp>
#include <echo/foundation/work_counters.hpp>
#include <miniz.h>

#include "../../loader/common/hook_sites.hpp"

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <iphlpapi.h>
#include <tlhelp32.h>
#include <shlobj.h>
#pragma comment(lib, "iphlpapi.lib")
#pragma comment(lib, "ws2_32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "version.lib")

namespace echo::dist {
namespace {

namespace fs = std::filesystem;

Diagnostic refusal(std::string code, std::string message, std::string subject = {}) {
    return {Severity::Blocking, "PLAY." + std::move(code), std::move(message), std::move(subject), {}};
}

std::wstring widen(std::string_view text) {
    return std::wstring(text.begin(), text.end());   // callers pass ASCII only (is_launch_token)
}

bool is_launch_token(std::string_view text) {
    if (text.empty() || text.size() > 63) return false;
    return std::all_of(text.begin(), text.end(), [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' ||
               c == '.';
    });
}

std::optional<std::wstring> environment_variable(const wchar_t* name) {
    const DWORD needed = GetEnvironmentVariableW(name, nullptr, 0);
    if (needed == 0) return std::nullopt;
    std::wstring value(needed, L'\0');
    const DWORD written = GetEnvironmentVariableW(name, value.data(), needed);
    value.resize(written);
    return value;
}

bool iequals(std::wstring_view a, std::wstring_view b) {
    return a.size() == b.size() &&
           std::equal(a.begin(), a.end(), b.begin(), [](wchar_t x, wchar_t y) { return std::towlower(x) == std::towlower(y); });
}

// `full` is inside `root`'s directory tree. Used only to scope the GAME_RUNNING check to a test's
// own fake install (see PreflightOptions::running_check_scope); a real Play never sets scope, so
// this path is never taken outside a test.
bool path_under(const fs::path& full, const fs::path& root) {
    std::error_code ec;
    const fs::path canon_full = fs::weakly_canonical(full, ec);
    if (ec) return false;
    const fs::path canon_root = fs::weakly_canonical(root, ec);
    if (ec) return false;
    const fs::path rel = canon_full.lexically_relative(canon_root);
    return !rel.empty() && rel.native().compare(0, 2, L"..") != 0;
}

bool echovr_running(const std::optional<fs::path>& scope) {
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot == INVALID_HANDLE_VALUE) return false;
    PROCESSENTRY32W entry{};
    entry.dwSize = sizeof entry;
    bool found = false;
    for (BOOL more = Process32FirstW(snapshot, &entry); more && !found; more = Process32NextW(snapshot, &entry)) {
        if (!iequals(entry.szExeFile, L"echovr.exe")) continue;
        HANDLE proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, entry.th32ProcessID);
        // A game that has ended can stay listed while a handle to it is open (the editor holds the last
        // Play's until the next one starts). It is not running. An exit code of 259 reads as live.
        DWORD exit_code = 0;
        if (proc != nullptr && GetExitCodeProcess(proc, &exit_code) && exit_code != STILL_ACTIVE) {
            CloseHandle(proc);
            continue;
        }
        if (!scope) {
            if (proc != nullptr) CloseHandle(proc);
            found = true;
            break;
        }
        // Scoped: this echovr.exe counts only if it runs from inside `scope`. A process we cannot
        // inspect (access denied, exited between the snapshot and here) is NOT ours to clear --
        // fail closed, the same verdict as the unscoped check gives for every process.
        if (proc == nullptr) {
            found = true;
            break;
        }
        wchar_t path[4 * MAX_PATH];
        DWORD   size = static_cast<DWORD>(sizeof(path) / sizeof(path[0]));
        const bool got = QueryFullProcessImageNameW(proc, 0, path, &size);
        CloseHandle(proc);
        if (!got) {
            found = true;
            break;
        }
        found = path_under(fs::path(std::wstring(path, size)), *scope);
    }
    CloseHandle(snapshot);
    return found;
}

// The inherited environment with `overrides` replacing or adding entries, sorted by name as
// CreateProcess expects, in the double-NUL-terminated block form.
std::wstring environment_block(const std::vector<std::pair<std::wstring, std::wstring>>& overrides) {
    std::vector<std::wstring> entries;
    if (wchar_t* inherited = GetEnvironmentStringsW()) {
        for (const wchar_t* at = inherited; *at != L'\0'; at += wcslen(at) + 1) entries.emplace_back(at);
        FreeEnvironmentStringsW(inherited);
    }
    const auto name_of = [](const std::wstring& entry) {
        const std::size_t eq = entry.find(L'=', 1);   // drive entries such as "=C:=C:\" start with '='
        return std::wstring_view(entry).substr(0, eq);
    };
    for (const auto& [name, value] : overrides) {
        std::erase_if(entries, [&](const std::wstring& e) { return iequals(name_of(e), name); });
        entries.push_back(name + L"=" + value);
    }
    std::sort(entries.begin(), entries.end(), [&](const std::wstring& a, const std::wstring& b) {
        const std::wstring_view na = name_of(a), nb = name_of(b);
        return std::lexicographical_compare(na.begin(), na.end(), nb.begin(), nb.end(), [](wchar_t x, wchar_t y) {
            return std::towupper(x) < std::towupper(y);
        });
    });
    std::wstring block;
    for (const std::wstring& e : entries) block += e + L'\0';
    return block + L'\0';
}

std::string tcp_state_name(DWORD state) {
    switch (state) {
        case MIB_TCP_STATE_SYN_SENT: return "SYN_SENT";
        case MIB_TCP_STATE_SYN_RCVD: return "SYN_RCVD";
        case MIB_TCP_STATE_ESTAB: return "ESTABLISHED";
        case MIB_TCP_STATE_LISTEN: return "LISTEN";
        case MIB_TCP_STATE_FIN_WAIT1: return "FIN_WAIT1";
        case MIB_TCP_STATE_FIN_WAIT2: return "FIN_WAIT2";
        case MIB_TCP_STATE_CLOSE_WAIT: return "CLOSE_WAIT";
        case MIB_TCP_STATE_CLOSING: return "CLOSING";
        case MIB_TCP_STATE_LAST_ACK: return "LAST_ACK";
        case MIB_TCP_STATE_TIME_WAIT: return "TIME_WAIT";
        default: return "STATE_" + std::to_string(state);
    }
}

std::optional<std::vector<u8>> owner_table(bool udp, ULONG family) {
    std::vector<u8> buffer(16384);
    for (int attempt = 0; attempt < 4; ++attempt) {
        auto        size = static_cast<DWORD>(buffer.size());
        const DWORD rc = udp ? GetExtendedUdpTable(buffer.data(), &size, FALSE, family, UDP_TABLE_OWNER_PID, 0)
                             : GetExtendedTcpTable(buffer.data(), &size, FALSE, family, TCP_TABLE_OWNER_PID_ALL, 0);
        if (rc == NO_ERROR) return buffer;
        if (rc != ERROR_INSUFFICIENT_BUFFER) return std::nullopt;
        buffer.resize(size + 4096);   // the table can grow between the two calls
    }
    return std::nullopt;
}

std::array<u8, 16> v4_address(DWORD address) {
    std::array<u8, 16> out{};
    std::memcpy(out.data(), &address, 4);
    return out;
}

std::array<u8, 16> v6_address(const UCHAR (&address)[16]) {
    std::array<u8, 16> out{};
    std::copy(std::begin(address), std::end(address), out.begin());
    return out;
}

u16 port_of(DWORD port) { return ntohs(static_cast<u16>(port)); }

bool is_loopback(bool v6, const std::array<u8, 16>& a) {
    if (!v6) return a[0] == 127;
    static constexpr std::array<u8, 16> kLoopback6{0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1};
    const bool v4_mapped = std::all_of(a.begin(), a.begin() + 10, [](u8 b) { return b == 0; }) && a[10] == 0xFF && a[11] == 0xFF;
    return a == kLoopback6 || (v4_mapped && a[12] == 127);
}

bool is_unspecified(bool v6, const std::array<u8, 16>& a) {
    return std::all_of(a.begin(), a.begin() + (v6 ? 16 : 4), [](u8 b) { return b == 0; });
}

std::string endpoint(bool v6, const std::array<u8, 16>& a, u16 port) {
    char text[INET6_ADDRSTRLEN] = {};
    inet_ntop(v6 ? AF_INET6 : AF_INET, a.data(), text, sizeof text);
    return v6 ? "[" + std::string(text) + "]:" + std::to_string(port) : std::string(text) + ":" + std::to_string(port);
}

}  // namespace

fs::path game_exe(const fs::path& install_root) { return install_root / "bin" / "win10" / "echovr.exe"; }

fs::path game_root(const fs::path& game_folder) {
    if (game_folder.empty()) return {};
    fs::path folder = game_folder.lexically_normal();
    if (!folder.has_filename() && folder.has_relative_path()) folder = folder.parent_path();
    std::error_code ec;
    const auto holds_game = [&ec](const fs::path& root) { return fs::is_regular_file(game_exe(root), ec); };
    const auto named = [](const fs::path& p, const wchar_t* name) { return _wcsicmp(p.filename().c_str(), name) == 0; };
    const fs::path parent = folder.parent_path();
    if (holds_game(folder)) return folder;
    if (named(folder, L"bin") && holds_game(parent)) return parent;
    if (named(folder, L"win10") && named(parent, L"bin") && holds_game(parent.parent_path())) return parent.parent_path();
    return {};
}

fs::path r14_log_dir(const fs::path& install_root) { return install_root / "_local" / "r14logs"; }

Result<fs::path> nevr_root_folder() {
    if (test_copy()) return std::vector{refusal("TEST_COPY", kTestCopyRefusal)};
    if (auto local = environment_variable(L"LOCALAPPDATA"); local && !local->empty()) {
        return fs::path(*local) / std::wstring(nevr_layout::kRootUnderLocalAppData);
    }
    return std::vector{refusal("NO_LOCALAPPDATA", "LOCALAPPDATA is not set, so there is no nEVR folder for the map loader")};
}

fs::path nevr_plugin_dll(const fs::path& nevr_root) {
    return nevr_root / std::wstring(nevr_layout::kPluginsDir) / std::string(kfclvl::kLoaderDllName);
}

Result<fs::path> default_loader_root() {
    if (auto root = environment_variable(kfclvl::kRootEnvVar.data()); root && !root->empty()) return fs::path(*root);
    Result<fs::path> nevr = nevr_root_folder();
    if (!nevr.has_value()) return nevr;
    return nevr.value() / std::wstring(nevr_layout::kLoaderRootUnderNevrRoot);
}

fs::path maps_folder(const fs::path& install_root, const fs::path& root_override) {
    const std::wstring maps(kfclvl::kMapsDirName);
    if (!root_override.empty()) return root_override / maps;
    if (auto root = environment_variable(kfclvl::kRootEnvVar.data()); root && !root->empty()) return fs::path(*root) / maps;
    return install_root.empty() ? fs::path{} : install_root / "bin" / "win10" / "plugins" / "echomaps" / maps;
}

std::string version_info_string(const fs::path& file, std::wstring_view key) {
    DWORD       ignored = 0;
    const DWORD size = GetFileVersionInfoSizeW(file.c_str(), &ignored);
    if (size == 0) return {};
    std::vector<u8> info(size);
    if (!GetFileVersionInfoW(file.c_str(), 0, size, info.data())) return {};
    struct Translation { WORD language, codepage; };
    Translation* translations = nullptr;
    UINT         bytes = 0;
    if (!VerQueryValueW(info.data(), L"\\VarFileInfo\\Translation", reinterpret_cast<void**>(&translations), &bytes) ||
        translations == nullptr || bytes < sizeof(Translation)) {
        return {};
    }
    wchar_t block[64];
    swprintf_s(block, L"\\StringFileInfo\\%04x%04x\\", translations[0].language, translations[0].codepage);
    const std::wstring query = block + std::wstring(key);
    wchar_t*           value = nullptr;
    UINT               length = 0;
    if (!VerQueryValueW(info.data(), query.c_str(), reinterpret_cast<void**>(&value), &length) || value == nullptr || length == 0) return {};
    const std::wstring_view text(value, wcsnlen(value, length));
    std::string             out;
    for (const wchar_t c : text) out += c < 0x80 ? static_cast<char>(c) : '?';   // VERSIONINFO strings we compare are ASCII
    return out;
}

bool has_managed_plugin_entry(std::string_view yaml) {
    constexpr std::string_view open = "# >>> EchoConstruct: EchoMapLoader";
    constexpr std::string_view close = "# <<< EchoConstruct: EchoMapLoader";
    bool inside = false, named = false, enabled = false;
    for (std::size_t at = 0; at < yaml.size();) {
        std::size_t end = yaml.find('\n', at);
        if (end == std::string_view::npos) end = yaml.size();
        std::string_view line = yaml.substr(at, end - at);
        at = end + 1;
        while (!line.empty() && (line.front() == ' ' || line.front() == '\t')) line.remove_prefix(1);
        while (!line.empty() && (line.back() == ' ' || line.back() == '\r' || line.back() == '\t')) line.remove_suffix(1);
        if (!inside) {
            inside = line.starts_with(open);
            continue;
        }
        if (line.starts_with(close)) return named && enabled;
        if (line == "- name: EchoMapLoader") named = true;
        else if (line == "enabled: true") enabled = true;
    }
    return false;
}

NevrPlayParts inspect_nevr_for_play(const fs::path& install_root, const fs::path& nevr_root) {
    NevrPlayParts   parts;
    std::error_code ec;
    const fs::path  host = game_exe(install_root).parent_path() / "BugSplat64.dll";
    if (fs::is_regular_file(host, ec) && version_info_string(host, L"ProductName") == "nEVR runtime") {
        parts.host = true;
        parts.host_version = version_info_string(host, L"ProductVersion");
    }
    const fs::path runtime = nevr_root / "nevr-runtime.dll";
    if (fs::is_regular_file(runtime, ec)) {
        parts.runtime = true;
        parts.runtime_version = version_info_string(runtime, L"ProductVersion");
    }
    const fs::path plugin = nevr_plugin_dll(nevr_root);
    if (fs::is_regular_file(plugin, ec)) {
        parts.plugin = true;
        parts.plugin_api = loader_api_version(plugin);
    }
    if (Result<std::vector<u8>> yaml = fs_bytes::read_all_bytes(nevr_root / "config.yaml"); yaml.has_value()) {
        const std::string_view text(reinterpret_cast<const char*>(yaml.value().data()), yaml.value().size());
        parts.plugin_entry = has_managed_plugin_entry(text);
        parts.update_paused = text.find("# >>> EchoConstruct: update pause") != std::string_view::npos;
    }
    const fs::path hold = nevr_root / std::wstring(nevr_layout::kLoaderRootUnderNevrRoot) / std::wstring(nevr_layout::kStateDir) / "hold.txt";
    parts.update_paused = parts.update_paused || fs::is_regular_file(hold, ec);
    return parts;
}

namespace {

// The profile's real nEVR folder, from the shell and not %LOCALAPPDATA%, which a self-test points at scratch.
bool inside_profile_nevr_root(const fs::path& dir) {
    PWSTR local = nullptr;
    if (FAILED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &local))) {
        CoTaskMemFree(local);
        return true;
    }
    const std::wstring root = (fs::path(local) / L"nevr").lexically_normal().wstring();
    CoTaskMemFree(local);
    std::error_code    ec;
    const std::wstring path = fs::absolute(dir, ec).lexically_normal().wstring();
    if (ec || path.size() < root.size() || !iequals(std::wstring_view(path).substr(0, root.size()), root)) return ec.operator bool();
    return path.size() == root.size() || path[root.size()] == L'\\' || path[root.size()] == L'/';
}

// Any echovr.exe in `dir` or above it, the dummy a test install carries included: a self-test may write maps
// only where no game could read them, so a different game version is never mistaken for a fake.
bool inside_game_install(const fs::path& dir) {
    std::error_code ec;
    fs::path        at = fs::absolute(dir, ec);
    if (ec) return true;
    for (;;) {
        if (fs::exists(at / "echovr.exe", ec) || ec) return true;
        if (!at.has_relative_path()) return false;
        at = at.parent_path();
    }
}

// Asked again right before every change: a folder on the way may have become a link since the last one.
bool may_change(const fs::path& path) { return !test_copy() || in_test_copy(path); }

void rename_file(const fs::path& from, const fs::path& to, std::error_code& ec) {
    if (may_change(from) && may_change(to)) fs::rename(from, to, ec);
    else ec = std::make_error_code(std::errc::permission_denied);
}

bool remove_file(const fs::path& file, std::error_code& ec) {
    if (may_change(file)) return fs::remove(file, ec);
    ec = std::make_error_code(std::errc::permission_denied);
    return false;
}

void make_folders(const fs::path& dir, std::error_code& ec) {
    if (may_change(dir)) fs::create_directories(dir, ec);
    else ec = std::make_error_code(std::errc::permission_denied);
}

Diagnostic maps_folder_unwritable(const fs::path& dir) {
    return refusal("MAPS_FOLDER",
                   "Windows did not let the editor write to " + echo::path_utf8(dir) +
                       ", the folder Echo VR loads maps from. Create that folder if it is missing, give your "
                       "Windows user Modify permission on it (right-click > Properties > Security > Edit), then try again. "
                       "Nothing was copied.",
                   echo::path_utf8(dir));
}

// Creates the folder and its parents. Under a self-test, refuses any folder inside a game install or the
// profile's real nEVR folder, and an empty path (no loader root at all).
Status prepare_maps_folder(const fs::path& dir) {
    Status status;
    if (dir.empty()) {
        status.add(refusal("NO_LOADER_ROOT", "Echo VR was not found on this PC, so there is no maps folder. No map was copied."));
        return status;
    }
    const bool a_games_folder = test_copy() ? !in_test_copy(dir) : inside_game_install(dir);
    if (game_launch_forbidden() && (a_games_folder || inside_profile_nevr_root(dir))) {
        status.add(Diagnostic{Severity::Blocking, "SELFTEST_NO_GAME_WRITE",
                              "a self-test never writes into the Echo VR folder or the real nevr folder; no map was copied",
                              echo::path_utf8(dir), {}});
        return status;
    }
    std::error_code ec;
    make_folders(dir, ec);
    if (!fs::is_directory(dir, ec)) status.add(maps_folder_unwritable(dir));
    return status;
}

// The writer puts "format", "name" and "level_hash" first in a manifest, and none of their values needs escaping.
constexpr std::string_view kNameKey = "\"name\": \"", kLevelHashKey = "\"level_hash\": \"";

Result<std::string> manifest_value(const fs::path& kfclvl, std::string_view key) {
    Result<std::string> manifest = read_map_manifest(kfclvl);
    if (!manifest.has_value()) return manifest;
    const std::string& text = manifest.value();
    const std::size_t  at = text.find(key);
    const std::size_t  end = at == std::string::npos ? std::string::npos : text.find('"', at + key.size());
    if (end == std::string::npos) return std::vector{refusal("MAP_READ", "The file's manifest.json names no map.", echo::path_utf8(kfclvl))};
    return text.substr(at + key.size(), end - at - key.size());
}

Result<std::string> level_of_map(const fs::path& kfclvl) { return manifest_value(kfclvl, kNameKey); }

// The same map file under another name; the level it is for stays. nullopt when it isn't a map file.
std::optional<std::vector<u8>> renamed_map(std::span<const u8> kfclvl, std::string_view name) {
    mz_zip_archive in{}, out{};
    if (!mz_zip_reader_init_mem(&in, kfclvl.data(), kfclvl.size(), 0)) return std::nullopt;
    const std::string manifest_member(kfclvl::kManifestMember);
    bool              renamed = false, ok = mz_zip_writer_init_heap(&out, 0, kfclvl.size() + 1024);
    for (mz_uint i = 0; ok && i < mz_zip_reader_get_num_files(&in); ++i) {
        char member[512];
        mz_zip_reader_get_filename(&in, i, member, sizeof member);
        if (member != manifest_member) {
            ok = mz_zip_writer_add_from_zip_reader(&out, &in, i);
            continue;
        }
        std::size_t size = 0;
        void* const bytes = mz_zip_reader_extract_to_heap(&in, i, &size, 0);
        if (bytes == nullptr) break;
        std::string manifest(static_cast<const char*>(bytes), size);
        mz_free(bytes);
        const std::size_t at = manifest.find(kNameKey);
        const std::size_t end = at == std::string::npos ? at : manifest.find('"', at + kNameKey.size());
        if (end == std::string::npos) break;
        manifest.replace(at + kNameKey.size(), end - at - kNameKey.size(), name);
        ok = renamed = mz_zip_writer_add_mem(&out, manifest_member.c_str(), manifest.data(), manifest.size(), MZ_NO_COMPRESSION);
    }
    void*       archive = nullptr;
    std::size_t size = 0;
    ok = ok && renamed && mz_zip_writer_finalize_heap_archive(&out, &archive, &size);
    std::optional<std::vector<u8>> result;
    if (ok) result.emplace(static_cast<const u8*>(archive), static_cast<const u8*>(archive) + size);
    mz_free(archive);
    mz_zip_writer_end(&out);
    mz_zip_reader_end(&in);
    return result;
}

constexpr std::size_t length(std::string_view text) { return text.size(); }

// The room for a map's name in the paths its loader uses; 0 when nothing fits.
std::size_t longest_map_name(const fs::path& maps_dir, bool older_loader) {
    constexpr std::size_t kLongestPath = 259, kHash = 16, kSha256 = 64, kDir = kfclvl::kOverlayPlatformDir.size();
    constexpr std::size_t kNewer = length("\\cache\\") + kHash + 1 + kDir + length("manifests\\") + kHash + 1 + kHash;
    constexpr std::size_t kOlder = length("\\cache\\") + 1 + kSha256 + 1 + kDir + length("packages\\") + kHash + length("_0.123456.tmp");
    const std::size_t     used = maps_dir.parent_path().native().size() + (older_loader ? kOlder : kNewer);
    if (used > kLongestPath) return 0;
    return older_loader ? std::min(kLongestPath - used, kfclvl::kMaxMapNameLength) : kfclvl::kMaxMapNameLength;
}

// The bytes beside `target`, under a name the loader never reads.
Result<fs::path> write_partial(const fs::path& target, std::span<const u8> bytes) {
    fs::path        partial = fs::path(target) += L".partial";
    std::error_code ec;
    for (int n = 2; fs::exists(partial, ec); ++n) partial = fs::path(target) += L"." + std::to_wstring(n) + L".partial";
    if (!may_change(partial)) return std::vector{maps_folder_unwritable(target.parent_path())};
    if (Status wrote = fs_bytes::write_all_bytes(partial, bytes); !wrote.ok()) {
        remove_file(partial, ec);
        std::vector<Diagnostic> why{maps_folder_unwritable(target.parent_path())};
        why.insert(why.end(), wrote.diagnostics().begin(), wrote.diagnostics().end());
        return why;
    }
    return partial;
}

// <dir>\<name> through a .partial file, so the loader never indexes half a file.
Result<fs::path> copy_map_into(const fs::path& dir, const fs::path& name, std::span<const u8> bytes, std::string_view busy) {
    const fs::path         target = dir / name;
    const Result<fs::path> written = write_partial(target, bytes);
    if (!written.has_value()) return written;
    const fs::path& partial = written.value();
    std::error_code ec;
    rename_file(partial, target, ec);
    if (ec) {
        remove_file(partial, ec);
        return std::vector{refusal("MAP_INSTALL", std::string(busy), echo::path_utf8(target))};
    }
    return target;
}

Result<std::vector<std::vector<u8>>> read_map_files(std::span<const fs::path> files) {
    if (files.empty()) return std::vector{refusal("MAP_FILE_NAME", "no map file to install", {})};
    std::vector<std::vector<u8>> contents;
    for (const fs::path& kfclvl : files) {
        // A Quest map file never goes into a PC maps folder, by its name or, renamed, by its manifest (follow-up 3.4.3).
        const auto quest_manifest = [&] {
            const Result<std::string> manifest = read_map_manifest(kfclvl);
            const std::optional<std::string> platform = manifest.has_value() ? kfclvl::manifest_platform(manifest.value()) : std::nullopt;
            return platform && *platform != "win10";
        };
        if (!perf::mutant("install-takes-quest-map") && (kfclvl::is_quest_map_file_name(kfclvl.filename().native()) || quest_manifest())) {
            return std::vector{Diagnostic{Severity::Blocking, "PLAY.INSTALL.QUEST_MAP",
                                          "This is a Quest map file; it does not go into the PC maps folder. Copy it to the "
                                          "headset's map storage instead.",
                                          echo::path_utf8(kfclvl), {}}};
        }
        const std::string name = echo::path_utf8(kfclvl.stem());
        if (!kfclvl::is_valid_map_name(name) || kfclvl.extension() != kfclvl::kExtension) {
            return std::vector{refusal("MAP_FILE_NAME", "a map file is named <map name>.kfclvl", echo::path_utf8(kfclvl))};
        }
        Result<std::vector<u8>> bytes = fs_bytes::read_all_bytes(kfclvl);
        if (!bytes.has_value()) return std::vector{refusal("MAP_READ", "the map file cannot be read", echo::path_utf8(kfclvl))};
        contents.push_back(std::move(bytes.value()));
    }
    return contents;
}

}  // namespace

std::optional<u32> loader_api_version(const fs::path& dll) {
    DWORD       ignored = 0;
    const DWORD size = GetFileVersionInfoSizeW(dll.c_str(), &ignored);
    if (size == 0) return std::nullopt;
    std::vector<u8> info(size);
    if (!GetFileVersionInfoW(dll.c_str(), 0, size, info.data())) return std::nullopt;
    VS_FIXEDFILEINFO* fixed = nullptr;
    UINT              fixed_size = 0;
    if (!VerQueryValueW(info.data(), L"\\", reinterpret_cast<void**>(&fixed), &fixed_size) || fixed == nullptr) {
        return std::nullopt;
    }
    return HIWORD(fixed->dwFileVersionMS);
}

namespace {

u32 le32(std::span<const u8> b, std::size_t at) {
    return u32{b[at]} | u32{b[at + 1]} << 8 | u32{b[at + 2]} << 16 | u32{b[at + 3]} << 24;
}
u32 le16(std::span<const u8> b, std::size_t at) { return u32{b[at]} | u32{b[at + 1]} << 8; }

// Serves RVAs of an exe image read from disk through its section table, as the loader maps them.
class PeFileBytes final : public loader::ByteSource {
public:
    explicit PeFileBytes(std::span<const u8> image) : image_(image) {
        if (image.size() < 0x40 || image[0] != 'M' || image[1] != 'Z') return;
        const std::size_t nt = le32(image, 0x3C);
        if (nt > image.size() || image.size() - nt < 26 || le32(image, nt) != 0x00004550u) return;   // "PE\0\0"
        if (le16(image, nt + 24) != 0x20Bu) return;                                                  // PE32+
        timestamp_ = le32(image, nt + 8);
        const std::size_t count = le16(image, nt + 6);
        const std::size_t table = nt + 24 + le16(image, nt + 20);
        for (std::size_t i = 0; i < count && table + (i + 1) * 40 <= image.size(); ++i) {
            const std::size_t row = table + i * 40;
            const Section s{le32(image, row + 12), le32(image, row + 16), le32(image, row + 20)};
            if (std::size_t{s.raw_offset} + s.raw_size <= image.size()) sections_.push_back(s);
        }
    }
    bool parsed() const { return !sections_.empty(); }
    u32  timestamp() const { return timestamp_; }
    bool read(std::uint32_t rva, std::uint8_t* dst, std::size_t n) const override {
        for (const Section& s : sections_) {
            if (rva >= s.rva && std::uint64_t{rva} + n <= std::uint64_t{s.rva} + s.raw_size) {
                std::memcpy(dst, image_.data() + s.raw_offset + (rva - s.rva), n);
                return true;
            }
        }
        return false;
    }

private:
    struct Section {
        u32 rva, raw_size, raw_offset;
    };
    std::span<const u8>  image_;
    std::vector<Section> sections_;
    u32                  timestamp_ = 0;
};

std::string hex_u32(u32 value) {
    char text[16];
    std::snprintf(text, sizeof text, "0x%X", value);
    return text;
}

}  // namespace

GameVersionCheck check_game_version(const fs::path& exe) {
    GameVersionCheck        out;
    Result<std::vector<u8>> bytes = fs_bytes::read_all_bytes(exe);
    if (!bytes.has_value()) return out;
    const PeFileBytes image(bytes.value());
    if (!image.parsed()) return out;
    out.readable = true;
    if (image.timestamp() != loader::kPinnedTimeDateStamp) {
        out.differences.push_back("the PE build timestamp is " + hex_u32(image.timestamp()) + ", not " +
                                  hex_u32(loader::kPinnedTimeDateStamp) + ": " +
                                  std::string(loader::site_use_effect(loader::SiteUse::TestLaunch)));
    }
    for (const loader::SiteDifference& d : loader::differing_sites(image)) {
        if (d.site->use == loader::SiteUse::TestPresses) continue;   // test harnesses only; Play never sets it
        std::string where = std::string(d.site->name) + " at rva " + hex_u32(d.site->rva);
        if (d.unreadable) {
            where += " is outside the file's sections";
        } else {
            char bytes_text[64];
            std::snprintf(bytes_text, sizeof bytes_text, " byte +%zu is %02X, expected %02X", d.offset, d.actual, d.expected);
            where += bytes_text;
        }
        out.differences.push_back(where + ": " + std::string(loader::site_use_effect(d.site->use)));
    }
    return out;
}

static void check_nevr_parts(const fs::path& install_root, const PreflightOptions& options, Status& status) {
    fs::path nevr_root = options.nevr_root;
    if (nevr_root.empty()) {
        Result<fs::path> found = nevr_root_folder();
        if (found.has_value()) nevr_root = found.value();
        else for (const Diagnostic& d : found.diagnostics()) status.add(d);
    }
    if (!nevr_root.empty()) {
        const NevrPlayParts nevr = inspect_nevr_for_play(install_root, nevr_root);
        if (!nevr.host || !nevr.runtime) {
            const fs::path missing = !nevr.host ? game_exe(install_root).parent_path() / "BugSplat64.dll" : nevr_root / "nevr-runtime.dll";
            status.add(refusal("NO_NEVR",
                               "Play needs nevr-runtime" + std::string(nevr.host ? ", and its runtime file is missing (Repair it" : " (install it") +
                                   " from Settings > Game; it needs the internet once)",
                               echo::path_utf8(missing)));
        }
        if (options.require_loader) {
            const fs::path dll = nevr_plugin_dll(nevr_root);
            if (!nevr.plugin) {
                status.add(refusal("NO_PLUGIN", "EchoConstruct's map loader is not in nevr's plugins folder; add it from Settings > Game",
                                   echo::path_utf8(dll)));
            } else if (nevr.plugin_api != kfclvl::kLoaderApiVersion) {
                status.add(refusal("NO_PLUGIN",
                                   "the map loader in nevr's plugins folder is API version " +
                                       (nevr.plugin_api ? std::to_string(*nevr.plugin_api) : std::string("unknown")) +
                                       ", this editor writes maps for version " + std::to_string(kfclvl::kLoaderApiVersion) +
                                       "; update it from Settings > Game",
                                   echo::path_utf8(dll)));
            }
            if (!nevr.plugin_entry) {
                status.add(refusal("NO_PLUGIN_ENTRY", "nevr's config.yaml does not list EchoConstruct's map loader; add it from Settings > Game",
                                   echo::path_utf8(nevr_root / "config.yaml")));
            }
        }
    }
}

Status preflight(const fs::path& install_root, const PreflightOptions& options) {
    Status          status;
    std::error_code ec;
    const fs::path  exe = game_exe(install_root);
    if (!fs::exists(exe, ec)) {
        status.add(refusal("NO_GAME", "echovr.exe is not in bin\\win10 of the game folder; check the game path in Settings", echo::path_utf8(exe)));
    } else if (options.check_game_version) {
        const GameVersionCheck version = check_game_version(exe);
        if (!version.readable) {
            status.add(refusal("GAME_VERSION", "echovr.exe could not be read as a 64-bit Windows program", echo::path_utf8(exe)));
        } else if (!version.ok()) {
            std::string sites;
            for (const std::string& d : version.differences) sites += (sites.empty() ? "" : "; ") + d;
            status.add(refusal("GAME_VERSION", "echovr.exe differs from the build the map loader supports at " +
                                                   std::to_string(version.differences.size()) + " place(s): " + sites,
                               echo::path_utf8(exe)));
        }
    }
    if (options.needs_nevr) check_nevr_parts(install_root, options, status);
    if (echovr_running(options.running_check_scope))
        status.add(refusal("GAME_RUNNING", "Echo VR is already running; close it first"));
    return status;
}

// <maps folder>\.testmap\staged_by_play.tsv: the copies Play put there, by name and content.
constexpr std::wstring_view kStagedList = L"staged_by_play.tsv";

static u64 fnv1a(std::span<const u8> bytes) {
    u64 hash = 0xcbf29ce484222325ull;
    for (const u8 b : bytes) hash = (hash ^ b) * 0x100000001b3ull;
    return hash;
}

static std::string staged_row(const fs::path& name, std::span<const u8> bytes) {
    return echo::path_utf8(name) + "\t" + std::to_string(bytes.size()) + "\t" + std::to_string(fnv1a(bytes));
}

static std::set<std::string> rows_in(const fs::path& list) {
    std::set<std::string> rows;
    std::ifstream         in(list, std::ios::binary);
    for (std::string row; std::getline(in, row);) rows.insert(std::move(row));
    return rows;
}

namespace {

// In the maps folder, rows as in kStagedList: the exports the editor put there, each with its project_column, and
// Play's own copies.
constexpr std::wstring_view kInstalledList = L"installed_by_echoconstruct.tsv";
// In the backup folder: the user's own maps, rows as in kStagedList and then the name each had in the maps folder.
constexpr std::wstring_view kOwnBackupList = L"own_maps_by_echoconstruct.tsv";

struct FileThere {
    bool            exists = true;
    bool            readable = false;   // false for a link or a folder too
    std::vector<u8> bytes;
    std::string     row;
};

FileThere file_there(const fs::path& file) {
    std::error_code     ec;
    const fs::file_type type = fs::symlink_status(file, ec).type();
    if (type == fs::file_type::not_found) return {.exists = false};
    if (type != fs::file_type::regular) return {};
    Result<std::vector<u8>> bytes = fs_bytes::read_all_bytes(file);
    if (!bytes.has_value()) return {};
    std::string row = staged_row(file.filename(), bytes.value());
    return {.readable = true, .bytes = std::move(bytes.value()), .row = std::move(row)};
}

bool is_link(const fs::path& path) {
    std::error_code     ec;
    const fs::file_type type = fs::symlink_status(path, ec).type();
    return type == fs::file_type::symlink || type == fs::file_type::junction;
}

// maps_dir is <plugins>\echomaps\maps: none of the three may lead out of the game.
std::optional<Diagnostic> behind_a_link(const fs::path& maps_dir) {
    for (const fs::path& dir : {maps_dir, maps_dir.parent_path(), maps_dir.parent_path().parent_path()}) {
        if (is_link(dir))
            return refusal("MAPS_FOLDER_LINK", "The game's maps folder is a link to another folder, so the editor changes nothing there. Copy the map file there yourself.",
                           echo::path_utf8(dir));
    }
    return std::nullopt;
}

template <class T>
std::vector<Diagnostic> why(const T& failed) { return {failed.diagnostics().begin(), failed.diagnostics().end()}; }

// The maps folder, ready to be written to.
Status open_maps_folder(const fs::path& maps_dir) {
    if (std::optional<Diagnostic> link = behind_a_link(maps_dir)) return Status(std::vector{std::move(*link)});
    return prepare_maps_folder(maps_dir);
}

// Before the copies: one that is not listed counts as somebody's map.
Status add_rows(const fs::path& list, std::span<const std::string> rows) {
    if (rows.empty()) return {};
    if (!may_change(list)) return Status(std::vector{maps_folder_unwritable(list.parent_path())});
    std::ofstream out(list, std::ios::binary | std::ios::app);
    for (const std::string& row : rows) out << row << '\n';
    out.close();
    return out ? Status{} : Status(std::vector{maps_folder_unwritable(list.parent_path())});
}

// A number, not the path: the list lies in the game's folder.
std::string project_column(std::string_view project) {
    return project.empty() ? std::string() : "\t" + std::to_string(fnv1a({reinterpret_cast<const u8*>(project.data()), project.size()}));
}

bool installed_by_editor(const std::set<std::string>& installed, const std::string& row) {
    const auto at = installed.lower_bound(row);
    return at != installed.end() && (*at == row || at->starts_with(row + "\t"));
}

fs::path backup_folder(const fs::path& maps_dir) { return maps_dir.parent_path() / L"backup"; }

// An earlier backup of `file` with these very bytes.
std::optional<fs::path> same_backup(const fs::path& file, std::span<const u8> bytes) {
    const std::wstring start = file.stem().native() + L" ";
    std::error_code    ec;
    for (fs::directory_iterator it(backup_folder(file.parent_path()), ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code unknown;
        if (!it->path().filename().native().starts_with(start) || it->file_size(unknown) != bytes.size()) continue;
        if (const FileThere saved = file_there(it->path()); saved.readable && std::ranges::equal(saved.bytes, bytes)) return it->path();
    }
    return std::nullopt;
}

Result<fs::path> back_up(const fs::path& file, const FileThere& there) {
    const fs::path  folder = backup_folder(file.parent_path());
    std::error_code ec;
    make_folders(folder, ec);
    if (there.readable && !is_link(folder)) {
        if (std::optional<fs::path> saved = same_backup(file, there.bytes)) return std::move(*saved);
    }
    SYSTEMTIME now{};
    GetLocalTime(&now);
    wchar_t time[32];
    swprintf_s(time, L" %04u-%02u-%02u %02u%02u%02u", now.wYear, now.wMonth, now.wDay, now.wHour, now.wMinute, now.wSecond);
    const std::wstring stem = file.stem().native() + time;
    fs::path           backup = folder / (stem + file.extension().native());
    for (int n = 2; fs::exists(backup, ec); ++n) backup = folder / (stem + L" " + std::to_wstring(n) + file.extension().native());
    if (there.readable && !is_link(folder) && may_change(backup) && fs_bytes::write_all_bytes(backup, there.bytes).ok()) {
        if (const Result<std::vector<u8>> saved = fs_bytes::read_all_bytes(backup); saved.has_value() && saved.value() == there.bytes) return backup;
    }
    return std::vector{Diagnostic{Severity::Blocking, kBackupFailed,
                                  "The game already has a map file called " + echo::path_utf8(file.filename()) +
                                      ", and it could not be backed up. It was left as it is, and your map was not put into the game.",
                                  echo::path_utf8(file), {}}};
}

// The newest kOwnBackups of each of these names stay. Only a file that is listed and unchanged goes.
void remove_older_own_backups(const fs::path& folder, const std::set<std::string>& names) {
    std::vector<std::string> rows;
    std::ifstream            in(folder / kOwnBackupList, std::ios::binary);
    for (std::string row; std::getline(in, row);) rows.push_back(std::move(row));
    for (const std::string& name : names) {
        std::set<fs::path> newest;
        for (auto row = rows.rbegin(); row != rows.rend(); ++row) {
            if (!row->ends_with("\t" + name)) continue;
            const fs::path backup = echo::path_from_utf8(row->substr(0, row->find('\t')));
            if (backup != backup.filename() || newest.contains(backup)) continue;
            const FileThere there = file_there(folder / backup);
            if (!there.readable || *row != there.row + "\t" + name) continue;
            std::error_code ec;
            if (newest.size() < kOwnBackups) newest.insert(backup);
            else remove_file(folder / backup, ec);
        }
    }
}

// One file of an export on its way into the game.
struct Incoming {
    fs::path                target, partial;
    FileThere               before;
    std::optional<fs::path> backup;
};

struct RemovedAtTheEnd {
    std::vector<fs::path> files;
    ~RemovedAtTheEnd() {
        std::error_code ec;
        for (const fs::path& file : files) remove_file(file, ec);
    }
};

// `failed` could not be replaced: puts back what was there instead of `replaced`, and says how that went.
Diagnostic undo_install(std::span<const Incoming> replaced, const fs::path& failed, std::vector<MapBackup>* not_put_back) {
    std::string stuck;
    for (const Incoming& file : replaced) {
        const std::string name = echo::path_utf8(file.target.filename());
        std::error_code   ec;
        if (!perf::mutant("old-maps-not-put-back")) {
            if (!file.before.exists && remove_file(file.target, ec)) continue;
            if (file.before.exists && copy_map_into(file.target.parent_path(), file.target.filename(), file.before.bytes, {}).has_value()) continue;
        }
        if (!file.before.exists) {
            stuck += " " + name + " is new there and could not be removed again.";
            continue;
        }
        std::optional<fs::path> backup = file.backup;
        if (!backup) {
            if (Result<fs::path> saved = back_up(file.target, file.before); saved.has_value()) backup = saved.value();
        }
        stuck += " The old " + name + (backup ? " is in " + echo::path_utf8(*backup) + "." : " could not be put back.");
        if (backup && not_put_back != nullptr) not_put_back->push_back({file.target, *backup});
    }
    return refusal("MAP_INSTALL",
                   "Your map was not put into the game, because Windows did not let the editor replace " + echo::path_utf8(failed.filename()) +
                       ". Is Echo VR running?" + (stuck.empty() ? " The game's maps are as they were." : stuck),
                   echo::path_utf8(failed));
}

}  // namespace

std::string play_test_name(std::size_t index) { return std::string(kPlayTestPrefix) + std::to_string(index); }

bool is_older_map_loader(const fs::path& dll) {
    std::error_code ec;
    if (!fs::is_regular_file(dll, ec)) return false;
    const std::string api = version_info_string(dll, L"MapLoaderApi");
    u32               number = 0;
    std::from_chars(api.data(), api.data() + api.size(), number);
    return number < kfclvl::kScriptNamesLoaderApi;
}

std::optional<Diagnostic> map_load_problem(const fs::path& kfclvl, std::string_view name, const fs::path& maps_dir, bool older_loader) {
    bool scripts = false;
    if (older_loader) {
        const Result<std::string> manifest = read_map_manifest(kfclvl);
        if (!manifest.has_value()) return manifest.diagnostics().front();
        scripts = manifest.value().find("\"loader_min\": " + std::to_string(kfclvl::kScriptNamesLoaderApi)) != std::string::npos;
    }
    return map_load_problem(scripts, name, maps_dir, older_loader);
}

std::optional<Diagnostic> map_load_problem(bool scripts, std::string_view name, const fs::path& maps_dir, bool older_loader) {
    const std::string update = " Update EVR-Runtime as soon as there is a version with the new map loader.";
    if (scripts && older_loader) {
        return refusal("OLD_LOADER", "This map has scripts, and the EVR-Runtime in this game is too old to load a map with scripts." + update,
                       std::string(name));
    }
    const std::size_t longest = longest_map_name(maps_dir, older_loader);
    if (name.size() <= longest) return std::nullopt;
    if (longest < play_test_name(0).size()) {
        return refusal("FOLDER_TOO_DEEP",
                       "Echo VR's folder has too long a path, so the game can't load maps there. Move Echo VR into a folder with a shorter path." +
                           (older_loader ? " The new map loader needs less room." + update : std::string()),
                       echo::path_utf8(maps_dir));
    }
    return refusal("NAME_TOO_LONG",
                   "The map's name is too long for Echo VR's folder on this PC, so the game can't load it: " + std::string(name) + " has " +
                       std::to_string(name.size()) + " characters, and " + std::to_string(longest) + " fit. Give the map a shorter name.",
                   std::string(name));
}

Result<GameInstall> install_into_game(std::span<const fs::path> files, const fs::path& maps_dir, std::string_view project,
                                      std::vector<MapBackup>* not_put_back) {
    const Result<std::vector<std::vector<u8>>> contents = read_map_files(files);
    if (!contents.has_value()) return why(contents);
    if (const Status ready = open_maps_folder(maps_dir); !ready.ok()) return why(ready);

    GameInstall              result{.map = maps_dir / files.front().filename()};
    std::vector<Incoming>    incoming;
    std::vector<std::string> rows;
    RemovedAtTheEnd          partials;
    for (std::size_t i = 0; i < files.size(); ++i) {
        const fs::path target = maps_dir / files[i].filename();
        FileThere      there = file_there(target);
        if (there.readable && there.bytes == contents.value()[i]) continue;
        const Result<fs::path> partial = write_partial(target, contents.value()[i]);
        if (!partial.has_value()) return why(partial);
        partials.files.push_back(partial.value());
        incoming.push_back({target, partial.value(), std::move(there), std::nullopt});
        rows.push_back(staged_row(files[i].filename(), contents.value()[i]) + project_column(project));
    }

    const std::set<std::string> installed = rows_in(maps_dir / kInstalledList);
    std::vector<std::string>    own_backups;
    std::set<std::string>       own_names;
    for (Incoming& file : incoming) {
        if (!file.before.exists || perf::mutant("install-without-backup")) continue;
        const bool own = installed_by_editor(installed, file.before.row);
        if (own && !project.empty() && installed.contains(file.before.row + project_column(project))) continue;
        const Result<fs::path> backup = back_up(file.target, file.before);
        if (!backup.has_value()) return why(backup);
        file.backup = backup.value();
        result.backups.push_back({file.target, backup.value()});
        if (!own) continue;
        const std::string name = echo::path_utf8(file.target.filename());
        own_backups.push_back(staged_row(backup.value().filename(), file.before.bytes) + "\t" + name);
        own_names.insert(name);
    }
    if (const Status listed = add_rows(maps_dir / kInstalledList, rows); !listed.ok()) return why(listed);

    for (std::size_t i = 0; i < incoming.size(); ++i) {
        std::error_code ec;
        rename_file(incoming[i].partial, incoming[i].target, ec);
        if (ec) return std::vector{undo_install(std::span(incoming).first(i), incoming[i].target, not_put_back)};
    }
    // A backup that can't be listed only stays longer.
    if (add_rows(backup_folder(maps_dir) / kOwnBackupList, own_backups).ok()) remove_older_own_backups(backup_folder(maps_dir), own_names);
    return result;
}

Status put_map_back(const MapBackup& map) {
    const fs::path maps_dir = map.file.parent_path();
    if (Status ready = open_maps_folder(maps_dir); !ready.ok()) return ready;
    const FileThere backup = file_there(map.backup);
    if (!backup.readable) return Status(std::vector{refusal("MAP_READ", "The backup of the old map can't be read, so nothing was changed.", echo::path_utf8(map.backup))});
    const FileThere there = file_there(map.file);
    if (there.exists && there.bytes == backup.bytes) return {};
    if (there.exists && !installed_by_editor(rows_in(maps_dir / kInstalledList), there.row))
        return Status(std::vector{refusal("MAP_CHANGED", "The map in the game was changed since, so it was left as it is. The old one is still in the backup folder.",
                                          echo::path_utf8(map.file))});
    const Result<fs::path> copied = copy_map_into(maps_dir, map.file.filename(), backup.bytes, "could not put the old map back; is the game running?");
    return copied.has_value() ? Status{} : Status(why(copied));
}

Result<fs::path> install_map_file(const fs::path& kfclvl, const fs::path& maps_dir) {
    return install_map_files(std::span(&kfclvl, 1), maps_dir);
}

Result<fs::path> install_map_files(std::span<const fs::path> files, const fs::path& maps_dir) {
    const Result<GameInstall> installed = install_into_game(files, maps_dir);
    if (!installed.has_value()) return why(installed);
    return installed.value().map;
}

Status take_test_maps_out(const fs::path& maps_dir) {
    const fs::path  list = maps_dir / kPlayTestList;
    std::error_code ec;
    if (!fs::exists(list, ec)) return {};
    if (Status ready = open_maps_folder(maps_dir); !ready.ok()) return ready;
    for (const std::string& row : rows_in(list)) {
        const std::string name = row.substr(0, row.find('\t'));
        if (!is_play_test_name(name)) continue;
        const fs::path  file = maps_dir / echo::path_from_utf8(name);
        const FileThere there = file_there(file);
        const bool      locked = there.exists && !there.readable && fs::is_regular_file(fs::symlink_status(file, ec));
        const bool      ours = there.readable && (there.row == row || perf::mutant("take-out-any-map"));
        if (locked || (ours && !remove_file(file, ec)))
            return Status(std::vector{refusal("MAP_REMOVE", "The EchoConstruct test map could not be removed from the maps folder; is the game running?", echo::path_utf8(file))});
    }
    remove_file(list, ec);
    return ec ? Status(std::vector{maps_folder_unwritable(maps_dir)}) : Status{};
}

Result<std::vector<fs::path>> put_test_map_in(std::span<const fs::path> files, const fs::path& maps_dir) {
    Result<std::vector<std::vector<u8>>> contents = read_map_files(files);
    if (!contents.has_value()) return why(contents);
    if (const Status ready = open_maps_folder(maps_dir); !ready.ok()) return why(ready);
    if (const Status cleared = take_test_maps_out(maps_dir); !cleared.ok()) return why(cleared);

    std::vector<fs::path>              targets;
    std::vector<std::string>           rows;
    std::map<std::string, std::wstring> level_files;   // level -> our file for it
    for (std::size_t i = 0; i < files.size(); ++i) {
        const Result<std::string> level = manifest_value(files[i], kLevelHashKey);
        if (!level.has_value()) return why(level);
        const std::string              name = play_test_name(i);
        std::optional<std::vector<u8>> test_map = renamed_map(contents.value()[i], name);
        if (!test_map) return std::vector{refusal("MAP_READ", "The map file could not be prepared for the test.", echo::path_utf8(files[i]))};
        contents.value()[i] = std::move(*test_map);
        targets.push_back(maps_dir / (name + std::string(kfclvl::kExtension)));
        level_files[level.value()] = targets.back().filename().native();
        rows.push_back(staged_row(targets.back().filename(), contents.value()[i]));
    }
    std::error_code ec;
    for (fs::directory_iterator it(maps_dir, ec), end; !ec && it != end; it.increment(ec)) {
        const fs::path& file = it->path();
        if (_wcsicmp(file.extension().c_str(), fs::path(kfclvl::kExtension).c_str()) != 0) continue;
        if (!std::ranges::any_of(level_files, [&](const auto& ours) { return kfclvl::format2::pick_precedes(file.filename().native(), ours.second); })) continue;
        const Result<std::string> level = manifest_value(file, kLevelHashKey);
        const auto                ours = level.has_value() ? level_files.find(level.value()) : level_files.end();
        if (ours != level_files.end() && kfclvl::format2::pick_precedes(file.filename().native(), ours->second))
            return std::vector{refusal("PLAYER_MAP_WINS", "The game would load " + echo::path_utf8(file.filename()) +
                                                              " from its maps folder instead of the map you are testing. Move that file out of the folder, then press Play again.",
                                       echo::path_utf8(file))};
    }
    for (const fs::path& target : targets) {
        // A test map that was changed since Play put it there.
        const FileThere there = file_there(target);
        if (!there.exists) continue;
        if (const Result<fs::path> backup = back_up(target, there); !backup.has_value()) return why(backup);
    }
    if (const Status listed = add_rows(maps_dir / kPlayTestList, rows); !listed.ok()) return why(listed);
    for (std::size_t i = 0; i < files.size(); ++i) {
        const Result<fs::path> copied = copy_map_into(maps_dir, targets[i].filename(), contents.value()[i],
                                                      "could not put the EchoConstruct test map into the maps folder; is the game running?");
        if (copied.has_value()) continue;
        (void)take_test_maps_out(maps_dir);
        return why(copied);
    }
    return targets;
}

Result<fs::path> install_test_map_file(const fs::path& kfclvl, const fs::path& maps_dir) {
    return install_test_map_files(std::span(&kfclvl, 1), maps_dir);
}

fs::path moved_maps_folder(const fs::path& maps_dir) { return maps_dir.parent_path() / L"Moved by EchoConstruct"; }

Status clear_test_maps(const fs::path& maps_dir, std::vector<fs::path>* moved) {
    const fs::path              dir = maps_dir / std::wstring(kfclvl::kTestMapsDirName);
    const std::set<std::string> ours = rows_in(dir / kStagedList);
    std::vector<fs::path>       found;
    std::error_code             ec;
    for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code kind;
        if (it->is_regular_file(kind) && _wcsicmp(it->path().extension().c_str(), fs::path(kfclvl::kExtension).c_str()) == 0) found.push_back(it->path());
    }
    for (const fs::path& file : found) {
        const Result<std::vector<u8>> bytes = fs_bytes::read_all_bytes(file);
        std::error_code               failed;
        if (bytes.has_value() && ours.contains(staged_row(file.filename(), bytes.value()))) {
            remove_file(file, failed);
        } else {
            const fs::path folder = moved_maps_folder(maps_dir);
            fs::path       target = folder / file.filename();
            make_folders(folder, failed);
            // The move never replaces a file, so a name taken meanwhile fails instead of losing the other map.
            for (int n = 2; !failed && fs::exists(target, failed); ++n)
                target = folder / ((fs::path(file.stem()) += L"_" + std::to_wstring(n)) += file.extension());
            if (!failed && !(may_change(file) && may_change(target))) failed = std::make_error_code(std::errc::permission_denied);
            if (!failed && !::MoveFileExW(file.c_str(), target.c_str(), MOVEFILE_COPY_ALLOWED)) failed.assign(static_cast<int>(::GetLastError()), std::system_category());
            if (!failed && moved != nullptr) moved->push_back(target);
        }
        if (failed) {
            return Status(std::vector{refusal("MAP_INSTALL", "could not clear the test maps folder; is the game running?", echo::path_utf8(file))});
        }
    }
    return {};
}

Result<fs::path> install_test_map_files(std::span<const fs::path> files, const fs::path& maps_dir, std::vector<fs::path>* moved) {
    Result<std::vector<std::vector<u8>>> contents = read_map_files(files);
    if (!contents.has_value()) return std::vector<Diagnostic>(contents.diagnostics().begin(), contents.diagnostics().end());

    const fs::path dir = maps_dir / std::wstring(kfclvl::kTestMapsDirName);
    if (Status ready = prepare_maps_folder(dir); !ready.ok()) {
        return std::vector<Diagnostic>(ready.diagnostics().begin(), ready.diagnostics().end());
    }
    // Under -testmap the loader indexes every file here, so an older test map would compete with this one.
    if (Status cleared = clear_test_maps(maps_dir, moved); !cleared.ok()) {
        return std::vector<Diagnostic>(cleared.diagnostics().begin(), cleared.diagnostics().end());
    }
    {
        // Before the copies: one that is not listed would count as somebody's map. Without the list they are only moved.
        if (!may_change(dir / kStagedList)) return std::vector{maps_folder_unwritable(dir)};
        std::ofstream list(dir / kStagedList, std::ios::binary | std::ios::trunc);
        for (std::size_t i = 0; i < files.size(); ++i) list << staged_row(files[i].filename(), contents.value()[i]) << '\n';
    }
    for (std::size_t i = 0; i < files.size(); ++i) {
        Result<fs::path> copied = copy_map_into(dir, files[i].filename(), contents.value()[i],
                                                "could not put the map into the test maps folder; is the game running?");
        if (!copied.has_value()) return copied;
    }
    return dir / files.front().filename();
}

std::size_t pick_winner(std::span<const std::wstring> files) {
    std::size_t best = 0;
    for (std::size_t i = 1; i < files.size(); ++i) {
        if (kfclvl::format2::pick_precedes(files[i], files[best])) best = i;
    }
    return best;
}

MapsScan scan_maps_folder(const fs::path& maps_dir) {
    MapsScan                                 scan;
    std::map<std::string, std::vector<fs::path>> by_level;
    std::error_code                          ec;
    const fs::path& dir = maps_dir;
    for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code kind;
        if (!it->is_regular_file(kind) || it->path().extension() != kfclvl::kExtension) continue;
        const Result<std::string> level = level_of_map(it->path());
        if (level.has_value()) by_level[level.value()].push_back(it->path());
        else scan.refused.push_back({it->path(), level.diagnostics().empty() ? std::string("The file cannot be read.") : level.diagnostics().front().message});
    }
    for (auto& [level, files] : by_level) {
        if (files.size() < 2) continue;
        std::vector<std::wstring> names;
        for (const fs::path& f : files) names.push_back(f.filename().wstring());
        const std::size_t winner = pick_winner(names);
        ShadowedMaps      group{level, files[winner], {}};
        for (std::size_t i = 0; i < files.size(); ++i) {
            if (i != winner) group.losers.push_back(files[i]);
        }
        scan.shadowed.push_back(std::move(group));
    }
    std::sort(scan.refused.begin(), scan.refused.end(), [](const RefusedMap& a, const RefusedMap& b) { return a.file < b.file; });
    return scan;
}

Result<fs::path> move_map_to_old(const fs::path& file) {
    const fs::path  dir = file.parent_path() / "old";
    std::error_code ec;
    make_folders(dir, ec);
    fs::path target = dir / file.filename();
    for (int n = 2; fs::exists(target, ec); ++n)
        target = dir / ((fs::path(file.stem()) += L"_" + std::to_wstring(n)) += file.extension());
    if (!may_change(file) || !may_change(target) || !::MoveFileExW(file.c_str(), target.c_str(), 0)) return std::vector{refusal("MAP_MOVE", "could not move the map file into maps\\old; is the game running?", echo::path_utf8(file))};
    return target;
}

std::string_view gametype_for_preset(std::string_view preset) {
    if (preset == "Arena") return "echo_arena";
    if (preset == "Combat") return "echo_combat";
    return "Social_2.0";
}

Result<PlayTarget> play_target(std::string_view map_name, std::string_view gametype) {
    const u64                self = static_cast<u64>(rad_hash(map_name));
    const std::optional<u64> host = play_level_for(self);
    if (!host || *host == self) return PlayTarget{std::string(map_name), std::string(gametype)};
    std::optional<std::string> host_name = stock_level_name(*host);
    if (!host_name) {
        return std::vector{refusal("HOST",
                                   "the game loads " + std::string(map_name) +
                                       " only inside its host level, which is not a stock level; Play the host map instead",
                                   std::string(map_name))};
    }
    return PlayTarget{std::move(*host_name), std::string(host_gametype(*host))};
}

std::string_view host_gametype(u64 host) {
    // Every stock combat map sits under the war room; the other hosts are lobbies.
    const u64           war_room = static_cast<u64>(rad_hash("mpl_combat_war_room"));
    Result<LevelFamily> family = level_family(host);
    const bool          combat = family.has_value() && std::ranges::find(family.value().parent_chain, war_room) !=
                                                           family.value().parent_chain.end();
    return gametype_for_preset(combat ? "Combat" : "Social");
}

Result<PlayTarget> host_copy_play_target(std::string_view host_copy, std::string_view stock_host) {
    const u64 host = static_cast<u64>(rad_hash(stock_host));
    if (!stock_level_name(host)) {
        return std::vector{refusal("HOST", std::string(stock_host) + " is not a stock level, so " + std::string(host_copy) + " cannot copy it",
                                   std::string(host_copy))};
    }
    return PlayTarget{std::string(host_copy), std::string(host_gametype(host))};
}

u8 offline_extra_from_name(std::string_view name) {
    if (name == "capturevp2") return kOfflineCaptureVp2;
    return 0;
}

namespace {

bool has_switch(const std::wstring& args, std::wstring_view name) {
    const std::wstring token = L"-" + std::wstring(name);
    for (size_t at = args.find(token); at != std::wstring::npos; at = args.find(token, at + 1)) {
        const size_t end = at + token.size();
        if ((at == 0 || args[at - 1] == L' ') && (end == args.size() || args[end] == L' ')) return true;
    }
    return false;
}

// CommandLineToArgvW's rules: backslashes double only before a quote, and an argument with a space, tab or
// quote (or none at all) is wrapped in quotes.
std::wstring quoted_argument(const std::wstring& arg) {
    if (!arg.empty() && arg.find_first_of(L" \t\"") == std::wstring::npos) return arg;
    std::wstring out = L"\"";
    std::size_t  backslashes = 0;
    for (const wchar_t c : arg) {
        if (c == L'\\') {
            ++backslashes;
            continue;
        }
        out.append(c == L'"' ? backslashes * 2 + 1 : backslashes, L'\\');
        backslashes = 0;
        out += c;
    }
    out.append(backslashes * 2, L'\\');
    out += L'"';
    return out;
}

bool is_map_option(const std::string& arg) { return arg == "-noovr" || arg == "-windowed" || arg == "-capturevp2"; }

}  // namespace

bool rlay_installed(const fs::path& install_root) {
    std::error_code ec;
    return fs::is_regular_file(install_root / "bin" / "win10" / "plugins" / "rlay.dll", ec);
}

std::wstring launch_arguments(const LaunchRequest& request) {
    const std::wstring level = widen(request.level);
    const std::wstring gametype = widen(request.gametype);
    std::wstring       args = L"-region usc -offline -windowed -level " + level + L" -gametype " + gametype;
    if (!request.player_sign_in) {
        args += L" -loginhost 127.0.0.1 -confighost 127.0.0.1 -radserverdbhost 127.0.0.1 -servermanagerhost 127.0.0.1";
    }
    if (request.no_update) args += L" -no-update";
    if ((request.extras & kOfflineCaptureVp2) != 0 && !has_switch(args, L"capturevp2")) args += L" -capturevp2";
    if (request.lobby_team == 1 || request.lobby_team == 2) args += L" -lobbyteam " + std::to_wstring(request.lobby_team);
    const std::wstring editors_own = args;
    for (const std::string& arg : request.user_args) {
        if (is_map_option(arg) && has_switch(editors_own, widen(arg).substr(1))) continue;
        args += L" " + quoted_argument(widen(arg));
    }
    return args;
}

Result<std::vector<std::string>> parse_launch_arguments(std::string_view text) {
    const auto refused = [](std::string why) {
        return Result<std::vector<std::string>>({Diagnostic{Severity::Blocking, "PLAY.LAUNCH_ARGS", "Launch arguments: " + why, {}, {}}});
    };
    std::vector<std::string> args;
    std::string              current;
    bool                     in_quotes = false;
    bool                     started = false;
    for (const char c : text) {
        if (static_cast<unsigned char>(c) < 0x20 && c != '\t') return refused("they hold a control character; type them on one line.");
        if (c == '"') {
            in_quotes = !in_quotes;
            started = true;
        } else if ((c == ' ' || c == '\t') && !in_quotes) {
            if (started) args.push_back(std::move(current));
            current.clear();
            started = false;
        } else {
            current += c;
            started = true;
        }
    }
    if (in_quotes) return refused("a double quote is not closed.");
    if (started) args.push_back(std::move(current));
    return args;
}

std::vector<std::string> take_out_unsafe_map_options(std::vector<std::string>& args) {
    const auto unsafe = std::ranges::stable_partition(args, is_map_option);
    std::vector<std::string> taken(unsafe.begin(), unsafe.end());
    args.erase(unsafe.begin(), unsafe.end());
    return taken;
}

std::vector<std::string> add_map_options(std::vector<std::string>& args, std::vector<std::string> of_map) {
    const std::vector<std::string> unsafe = take_out_unsafe_map_options(of_map);
    std::vector<std::string>       left_out;
    for (auto option = unsafe.begin(); option != unsafe.end();) {
        const auto next = std::find_if(option + 1, unsafe.end(), [](const std::string& arg) { return arg.starts_with('-'); });
        const std::ranges::subrange with_values(option, next);
        if (std::ranges::search(args, with_values).empty()) left_out.insert(left_out.end(), option, next);
        option = next;
    }
    for (std::string& option : of_map) {
        if (std::ranges::find(args, option) == args.end()) args.push_back(std::move(option));
    }
    return left_out;
}

namespace {
std::atomic<bool> g_identity_check_off{false};
}  // namespace

std::optional<ProcessIdentity> identify_process(void* process) {
    if (process == nullptr) return std::nullopt;
    FILETIME created{}, exited{}, kernel{}, user{};
    if (!GetProcessTimes(process, &created, &exited, &kernel, &user)) return std::nullopt;
    wchar_t path[4 * MAX_PATH];
    DWORD   size = static_cast<DWORD>(sizeof(path) / sizeof(path[0]));
    if (!QueryFullProcessImageNameW(process, 0, path, &size)) return std::nullopt;
    const DWORD pid = GetProcessId(process);
    if (pid == 0) return std::nullopt;
    return ProcessIdentity{static_cast<u32>(pid), (static_cast<u64>(created.dwHighDateTime) << 32) | created.dwLowDateTime,
                           std::wstring(path, size)};
}

bool is_same_process(const ProcessIdentity& recorded, void* process) {
    if (g_identity_check_off) return true;
    if (recorded.pid == 0 || recorded.created == 0 || recorded.image.empty()) return false;
    const std::optional<ProcessIdentity> live = identify_process(process);
    return live && live->pid == recorded.pid && live->created == recorded.created && iequals(live->image, recorded.image);
}

void set_identity_check_off_for_test(bool off) noexcept { g_identity_check_off = off; }

GameProcess::GameProcess(GameProcess&& other) noexcept
    : process_(std::exchange(other.process_, nullptr)),
      job_(std::exchange(other.job_, nullptr)),
      identity_(std::exchange(other.identity_, {})),
      started_(other.started_) {}

GameProcess& GameProcess::operator=(GameProcess&& other) noexcept {
    if (this != &other) {
        if (process_ != nullptr) CloseHandle(process_);
        if (job_ != nullptr) CloseHandle(job_);
        process_ = std::exchange(other.process_, nullptr);
        job_ = std::exchange(other.job_, nullptr);
        identity_ = std::exchange(other.identity_, {});
        started_ = other.started_;
    }
    return *this;
}

GameProcess::~GameProcess() {
    if (process_ != nullptr) CloseHandle(process_);
    if (job_ != nullptr) CloseHandle(job_);
}

bool GameProcess::running() const {
    return process_ != nullptr && WaitForSingleObject(process_, 0) == WAIT_TIMEOUT;
}

std::optional<u32> GameProcess::exit_code() const {
    DWORD code = 0;
    if (process_ == nullptr || running() || !GetExitCodeProcess(process_, &code)) return std::nullopt;
    return code;
}

bool GameProcess::kill() {
    if (process_ == nullptr) return true;
    if (!is_same_process(identity_, process_)) return false;
    if (job_ != nullptr) {
        TerminateJobObject(job_, 1);
    } else if (running()) {
        TerminateProcess(process_, 1);
    }
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    if (WaitForSingleObject(process_, 10000) != WAIT_OBJECT_0) return false;
    if (job_ == nullptr) return true;
    // The game's children (its crash reporter is an echovr.exe too) end a moment after it, and the next
    // Play's GAME_RUNNING check must not see them.
    for (;;) {
        JOBOBJECT_BASIC_ACCOUNTING_INFORMATION accounting{};
        if (!QueryInformationJobObject(job_, JobObjectBasicAccountingInformation, &accounting, sizeof accounting, nullptr)) return false;
        if (accounting.ActiveProcesses == 0) return true;
        if (std::chrono::steady_clock::now() >= deadline) return false;
        Sleep(20);
    }
}

std::optional<std::vector<u32>> GameProcess::tree() const {
    if (job_ == nullptr) return running() ? std::vector<u32>{identity_.pid} : std::vector<u32>{};
    // JOBOBJECT_BASIC_PROCESS_ID_LIST is two DWORDs and then the ids; ULONG_PTR storage keeps it aligned.
    std::vector<ULONG_PTR> buffer(256);
    for (int attempt = 0; attempt < 4; ++attempt) {
        auto* list = reinterpret_cast<JOBOBJECT_BASIC_PROCESS_ID_LIST*>(buffer.data());
        if (QueryInformationJobObject(job_, JobObjectBasicProcessIdList, list, static_cast<DWORD>(buffer.size() * sizeof(ULONG_PTR)),
                                      nullptr)) {
            std::vector<u32> pids;
            for (DWORD i = 0; i < list->NumberOfProcessIdsInList; ++i) pids.push_back(static_cast<u32>(list->ProcessIdList[i]));
            return pids;
        }
        if (GetLastError() != ERROR_MORE_DATA) return std::nullopt;
        buffer.resize(buffer.size() * 4);
    }
    return std::nullopt;
}

std::vector<std::pair<std::wstring, std::wstring>> launch_environment(const LaunchRequest& request) {
    std::vector<std::pair<std::wstring, std::wstring>> variables;
    if (!request.maps_root.empty()) variables.emplace_back(kfclvl::kRootEnvVar, request.maps_root.wstring());
    if (request.testmap) variables.emplace_back(nevr_layout::kTestMapEnvVar, L"1");
    if (!request.pose_set.empty()) variables.emplace_back(L"ECHOPOSERIG_POSES", std::wstring(request.pose_set.begin(), request.pose_set.end()));
    return variables;
}

namespace {
std::atomic<bool> g_launch_forbidden{false};
std::atomic<bool> g_test_copy{false};
fs::path          g_test_copy_folder;   // its real path; empty when that is unknown, and then nothing is inside
}  // namespace

void forbid_game_launch() noexcept { g_launch_forbidden = true; }
bool game_launch_forbidden() noexcept { return g_launch_forbidden; }
void mark_test_copy(const fs::path& own_folder) {
    std::error_code ec;
    g_test_copy_folder = fs::canonical(own_folder, ec);
    if (ec) g_test_copy_folder.clear();
    g_test_copy = true;
    forbid_game_launch();
}
bool test_copy() noexcept { return g_test_copy; }

bool in_test_copy(const fs::path& path) {
    if (!test_copy() || g_test_copy_folder.empty() || path.empty()) return false;
    std::error_code ec;
    const fs::path  real = fs::weakly_canonical(path, ec);
    if (ec) return false;
    const auto [own, inside] = std::mismatch(g_test_copy_folder.begin(), g_test_copy_folder.end(), real.begin(), real.end());
    return own == g_test_copy_folder.end() && inside != real.end();
}

bool inside_game_folder(const fs::path& dir) { return inside_game_install(dir); }

bool inside_quest_data(const fs::path& dir, std::span<const fs::path> roots) {
    std::error_code ec;
    const fs::path  at = fs::weakly_canonical(fs::absolute(dir, ec), ec);
    if (ec) return true;
    const std::wstring path = at.wstring();
    const auto under = [&](const fs::path& root) {
        if (root.empty()) return false;
        std::error_code root_ec;
        const std::wstring r = fs::weakly_canonical(fs::absolute(root, root_ec), root_ec).wstring();
        if (root_ec || r.empty() || path.size() < r.size() || !iequals(std::wstring_view(path).substr(0, r.size()), r)) return false;
        return path.size() == r.size() || path[r.size()] == L'\\' || path[r.size()] == L'/' || r.back() == L'\\';
    };
    for (const fs::path& root : roots)
        if (under(root)) return true;
    for (const wchar_t* variable : {L"ECHO_QUEST_CORPUS", L"ECHO_QUEST_PACKAGES"}) {
        wchar_t value[32768];
        const DWORD n = GetEnvironmentVariableW(variable, value, static_cast<DWORD>(std::size(value)));
        if (n > 0 && n < std::size(value) && under(fs::path(std::wstring(value, n)))) return true;
    }
    return false;
}

Result<GameProcess> launch_game(const LaunchRequest& request) {
    if (test_copy()) return std::vector{refusal("TEST_COPY", kTestCopyRefusal, request.level)};
    if (g_launch_forbidden) {
        return std::vector{refusal("SELFTEST_NO_LAUNCH", "a self-test never starts Echo VR; the game was not launched", request.level)};
    }
    if (!is_launch_token(request.level)) return std::vector{refusal("LEVEL", "a level name is letters, digits, '_' and '.'", request.level)};
    if (!is_launch_token(request.gametype)) return std::vector{refusal("GAMETYPE", "a gametype is letters, digits, '_' and '.'", request.gametype)};
    const auto pose_set_char = [](char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-'; };
    if (!std::all_of(request.pose_set.begin(), request.pose_set.end(), pose_set_char)) {
        return std::vector{refusal("POSE_SET", "a pose set is a rung id: letters, digits, '_' and '-'", request.pose_set)};
    }

    const fs::path exe = request.exe.empty() ? game_exe(request.install_root) : request.exe;
    const fs::path cwd = request.install_root / "bin" / "win10";
    std::wstring   command_line = L"\"" + exe.wstring() + L"\" " + launch_arguments(request);

    std::wstring environment = environment_block(launch_environment(request));

    STARTUPINFOW        startup{};
    PROCESS_INFORMATION info{};
    startup.cb = sizeof startup;
    HANDLE job = CreateJobObjectW(nullptr, nullptr);
    if (job == nullptr) {
        return std::vector{refusal("JOB", "the game's process group could not be created (Windows error " + std::to_string(GetLastError()) + ")")};
    }
    if (request.kill_on_close) {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
        limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        if (!SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof limits)) {
            const DWORD error = GetLastError();
            CloseHandle(job);
            return std::vector{refusal("JOB", "the game's process group could not be set to end with the runner (Windows error " +
                                                  std::to_string(error) + "), so it was not started")};
        }
    }
    // Suspended until it is in the job, so nothing it starts escapes the network guard.
    const auto started = std::chrono::steady_clock::now();
    if (!CreateProcessW(exe.c_str(), command_line.data(), nullptr, nullptr, FALSE, CREATE_UNICODE_ENVIRONMENT | CREATE_SUSPENDED,
                        environment.data(), cwd.c_str(), &startup, &info)) {
        const DWORD error = GetLastError();
        CloseHandle(job);
        return std::vector{refusal("LAUNCH", "the game could not be started (Windows error " + std::to_string(error) + ")", echo::path_utf8(exe))};
    }
    const auto abandon = [&] {
        TerminateProcess(info.hProcess, 1);
        WaitForSingleObject(info.hProcess, 10000);
        CloseHandle(info.hThread);
        CloseHandle(info.hProcess);
        CloseHandle(job);
    };
    // Recorded while it is still suspended. A later Stop or second Play checks it before closing anything,
    // so the editor can never close a game the player started himself.
    std::optional<ProcessIdentity> identity = identify_process(info.hProcess);
    if (!identity) {
        const DWORD error = GetLastError();
        abandon();
        return std::vector{refusal("IDENTITY", "the game's process could not be identified (Windows error " + std::to_string(error) +
                                                   "), so the editor could not safely close it later; it was not started")};
    }
    if (!AssignProcessToJobObject(job, info.hProcess)) {
        const DWORD error = GetLastError();
        abandon();
        return std::vector{refusal("JOB", "the game could not be put under the network guard (Windows error " + std::to_string(error) +
                                              "), so it was not started")};
    }
    ResumeThread(info.hThread);
    CloseHandle(info.hThread);
    return GameProcess(info.hProcess, job, std::move(*identity), started);
}

std::optional<std::vector<SocketRow>> read_socket_tables() {
    const std::optional<std::vector<u8>> tcp4 = owner_table(false, AF_INET);
    const std::optional<std::vector<u8>> tcp6 = owner_table(false, AF_INET6);
    const std::optional<std::vector<u8>> udp4 = owner_table(true, AF_INET);
    const std::optional<std::vector<u8>> udp6 = owner_table(true, AF_INET6);
    if (!tcp4 || !tcp6 || !udp4 || !udp6) return std::nullopt;

    std::vector<SocketRow> rows;
    const auto* t4 = reinterpret_cast<const MIB_TCPTABLE_OWNER_PID*>(tcp4->data());
    for (DWORD i = 0; i < t4->dwNumEntries; ++i) {
        const MIB_TCPROW_OWNER_PID& r = t4->table[i];
        rows.push_back({false, false, r.dwOwningPid, r.dwState, v4_address(r.dwLocalAddr), port_of(r.dwLocalPort),
                        v4_address(r.dwRemoteAddr), port_of(r.dwRemotePort)});
    }
    const auto* t6 = reinterpret_cast<const MIB_TCP6TABLE_OWNER_PID*>(tcp6->data());
    for (DWORD i = 0; i < t6->dwNumEntries; ++i) {
        const MIB_TCP6ROW_OWNER_PID& r = t6->table[i];
        rows.push_back({false, true, r.dwOwningPid, r.dwState, v6_address(r.ucLocalAddr), port_of(r.dwLocalPort),
                        v6_address(r.ucRemoteAddr), port_of(r.dwRemotePort)});
    }
    const auto* u4 = reinterpret_cast<const MIB_UDPTABLE_OWNER_PID*>(udp4->data());
    for (DWORD i = 0; i < u4->dwNumEntries; ++i) {
        const MIB_UDPROW_OWNER_PID& r = u4->table[i];
        rows.push_back({true, false, r.dwOwningPid, 0, v4_address(r.dwLocalAddr), port_of(r.dwLocalPort), {}, 0});
    }
    const auto* u6 = reinterpret_cast<const MIB_UDP6TABLE_OWNER_PID*>(udp6->data());
    for (DWORD i = 0; i < u6->dwNumEntries; ++i) {
        const MIB_UDP6ROW_OWNER_PID& r = u6->table[i];
        rows.push_back({true, true, r.dwOwningPid, 0, v6_address(r.ucLocalAddr), port_of(r.dwLocalPort), {}, 0});
    }
    return rows;
}

NetFindings NetJudge::judge(std::span<const SocketRow> rows, std::span<const u32> tree) {
    const auto in_tree = [&](u32 pid) { return pid != 0 && std::find(tree.begin(), tree.end(), pid) != tree.end(); };
    for (const SocketRow& row : rows) {
        if (!row.udp && in_tree(row.pid)) tree_tcp_ports_.insert({row.v6, row.local_port});
    }

    NetFindings found;
    const auto  report = [&](std::vector<std::string>& into, std::string line) {
        if (reported_.insert(line).second) into.push_back(std::move(line));
    };
    for (const SocketRow& row : rows) {
        if (row.udp) {
            if (!in_tree(row.pid) || is_loopback(row.v6, row.local)) continue;
            const std::string line = "udp " + endpoint(row.v6, row.local, row.local_port) + " bound (pid " + std::to_string(row.pid) + ")";
            if (is_unspecified(row.v6, row.local)) {
                report(found.notes, line + ": wildcard bind, logged only");
            } else {
                report(found.contacts, line + ": bound to a non-loopback address");
            }
            continue;
        }
        if (row.state == MIB_TCP_STATE_LISTEN || is_loopback(row.v6, row.remote) || is_unspecified(row.v6, row.remote)) continue;
        const std::string peer = endpoint(row.v6, row.remote, row.remote_port) + " " + tcp_state_name(row.state);
        if (in_tree(row.pid)) {
            report(found.contacts, peer + " (pid " + std::to_string(row.pid) + ")");
        } else if (row.state == MIB_TCP_STATE_TIME_WAIT && tree_tcp_ports_.contains({row.v6, row.local_port})) {
            report(found.contacts, peer + " (local port " + std::to_string(row.local_port) + " of the game, closed between scans)");
        }
    }
    return found;
}

std::vector<std::string> non_loopback_peers(u32 pid) {
    const std::optional<std::vector<SocketRow>> rows = read_socket_tables();
    if (!rows) return {"the socket tables could not be read"};
    NetJudge  judge;
    const u32 tree[] = {pid};
    return judge.judge(*rows, tree).contacts;
}

std::optional<u64> free_bytes(const fs::path& path) {
    ULARGE_INTEGER available{};
    if (!GetDiskFreeSpaceExW(path.root_path().c_str(), &available, nullptr, nullptr)) return std::nullopt;
    return available.QuadPart;
}

struct PlayWatch::Guard {
    GameProcess            process;
    SocketReader           read_sockets;
    std::atomic<bool>      killed{false};
    std::atomic<bool>      stop{false};
    std::mutex             mutex;
    std::vector<PlayEvent> pending;
    std::thread            thread;

    ~Guard() {
        stop = true;
        if (thread.joinable()) thread.join();
    }

    void publish(std::string_view marker_id, std::vector<std::string> lines) {
        if (lines.empty()) return;
        const auto since = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - process.started());
        const std::lock_guard lock(mutex);
        for (std::string& line : lines) pending.push_back({since, "guard", find_marker(marker_id), std::move(line)});
    }

    void stop_game(std::vector<std::string> reasons) {
        killed = true;   // before the kill: whoever sees the game gone must also see why
        process.kill();
        publish("net_peer", std::move(reasons));
    }

    void run() {
        NetJudge judge;
        for (;;) {
            const bool                                  last = stop.load();
            const std::optional<std::vector<u32>>       tree = process.tree();
            const std::optional<std::vector<SocketRow>> rows = tree ? read_sockets() : std::nullopt;
            if (!tree || !rows) {
                stop_game({std::string(tree ? "the socket tables" : "the game's process list") +
                           " could not be read, so the network guard stopped the game"});
                return;
            }
            NetFindings found = judge.judge(*rows, *tree);
            publish("udp_bound", std::move(found.notes));
            if (!found.contacts.empty()) stop_game(std::move(found.contacts));
            if (tree->empty() || last) return;   // this was the scan after the tree had gone
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }
};

PlayWatch::PlayWatch(GameProcess process, const fs::path& install_root, std::string_view level, const fs::path& maps_root,
                     NetworkGuard guard, SocketReader read_sockets)
    : guard_(std::make_unique<Guard>()),
      log_dir_(r14_log_dir(install_root)),
      level_hash_(static_cast<u64>(rad_hash(level))) {
    logs_.push_back({"loader", LogTail(maps_root / std::wstring(kfclvl::kLoaderLogName))});
    // nevr's log hook does not pass lines on to the engine, so under nevr the r14 log holds only the banner
    if (fs::path nevr_logs = nevr_log_dir(maps_root); !nevr_logs.empty()) nevr_logs_.emplace(std::move(nevr_logs), process.pid(), process.created());
    guard_->process = std::move(process);
    if (guard == NetworkGuard::Off) return;
    guard_->read_sockets = read_sockets ? std::move(read_sockets) : SocketReader(read_socket_tables);
    guard_->thread = std::thread([guard = guard_.get()] { guard->run(); });
}

PlayWatch::PlayWatch(GameProcess process, const fs::path& install_root, std::string_view level, std::vector<FollowedLog> logs)
    : guard_(std::make_unique<Guard>()),
      log_dir_(r14_log_dir(install_root)),
      level_hash_(static_cast<u64>(rad_hash(level))),
      logs_(std::move(logs)) {
    guard_->process = std::move(process);
}

PlayWatch::PlayWatch(PlayWatch&&) noexcept = default;
PlayWatch& PlayWatch::operator=(PlayWatch&&) noexcept = default;
PlayWatch::~PlayWatch() = default;

GameProcess&       PlayWatch::process() noexcept { return guard_->process; }
const GameProcess& PlayWatch::process() const noexcept { return guard_->process; }
bool               PlayWatch::killed_for_network() const noexcept { return guard_->killed; }
bool               PlayWatch::network_guarded() const noexcept { return guard_->thread.joinable(); }

void PlayWatch::finish() {
    guard_->process.kill();
    if (guard_->thread.joinable()) guard_->thread.join();
}

std::optional<fs::path> PlayWatch::game_log() const {
    if (nevr_logs_) return nevr_logs_->newest();
    if (!game_log_) return std::nullopt;
    return game_log_->file();
}

std::vector<PlayEvent> PlayWatch::poll() {
    std::vector<PlayEvent> events;
    const auto             since = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - guard_->process.started());

    {
        const std::lock_guard lock(guard_->mutex);
        events.swap(guard_->pending);
    }
    std::vector<std::string> game_lines;
    if (nevr_logs_) {
        game_lines = nevr_logs_->poll();
    } else {
        if (!game_log_) {
            if (auto file = find_game_log(log_dir_, guard_->process.pid())) game_log_.emplace(*file);
        }
        if (game_log_) game_lines = game_log_->poll();
    }
    const auto take = [&](std::string_view source, std::size_t log, std::vector<std::string> lines) {
        for (std::string& line : lines) {
            const Marker* marker = classify_log_line(line, level_hash_);
            if (marker != nullptr && marker_log_.try_emplace(marker->id, log).first->second != log) marker = nullptr;
            events.push_back({since, source, marker, std::move(line)});
        }
    };
    take("game", 0, std::move(game_lines));
    for (std::size_t i = 0; i < logs_.size(); ++i) take(logs_[i].source, i + 1, logs_[i].tail.poll());
    return events;
}

}  // namespace echo::dist

namespace echo::dist {

std::string sanitized_map_name(std::string_view text) {
    std::string name;
    for (char c : text) {
        const char lower = (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
        const bool ok = (lower >= 'a' && lower <= 'z') || (lower >= '0' && lower <= '9') || lower == '_';
        name += ok ? lower : '_';
    }
    if (name.empty() || name[0] < 'a' || name[0] > 'z') name = "map_" + name;
    return name.substr(0, kfclvl::kMaxMapNameLength);
}

std::string derived_map_name(std::string_view project_stem, std::string_view level,
                             const std::function<bool(std::string_view)>& is_stock) {
    if (!project_stem.empty()) {
        std::string from_project = sanitized_map_name(project_stem);
        if (!is_stock(from_project)) return from_project;
    }
    if (!is_stock(level)) return sanitized_map_name(level);
    return sanitized_map_name(std::string(level) + "_custom");
}

}  // namespace echo::dist
