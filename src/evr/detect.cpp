#include "evr_internal.hpp"

#include <windows.h>
#include <tlhelp32.h>

#include <cstdlib>
#include <memory>
#include <mutex>

#include <yyjson.h>

#include <echo/foundation/app_data.hpp>

namespace echo::evr {

using namespace detail;

namespace detail {

namespace {

struct DocFree { void operator()(yyjson_doc* d) const { yyjson_doc_free(d); } };
struct MutDocFree { void operator()(yyjson_mut_doc* d) const { yyjson_mut_doc_free(d); } };
struct TextFree { void operator()(char* text) const { std::free(text); } };
using Doc = std::unique_ptr<yyjson_doc, DocFree>;

Doc parse_object(std::string_view json) {
    Doc doc(yyjson_read(json.data(), json.size(), 0));
    if (doc && !yyjson_is_obj(yyjson_doc_get_root(doc.get()))) doc.reset();
    return doc;
}

// Only "1.2.3": a version names a folder.
std::string version_of(yyjson_val* v) {
    if (!yyjson_is_str(v)) return {};
    std::string text(yyjson_get_str(v), yyjson_get_len(v));
    return parse_version(text) ? text : std::string();
}

// A game that has ended stays listed while somebody holds a handle to it, and the editor holds the last Play's.
bool has_ended(DWORD pid) {
    const HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (process == nullptr) return false;
    DWORD exit_code = STILL_ACTIVE;
    const bool ended = GetExitCodeProcess(process, &exit_code) && exit_code != STILL_ACTIVE;
    CloseHandle(process);
    return ended;
}

bool any_game_running() {
    const HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot == INVALID_HANDLE_VALUE) return false;
    PROCESSENTRY32W entry{};
    entry.dwSize = sizeof entry;
    bool found = false;
    for (BOOL more = Process32FirstW(snapshot, &entry); more && !found; more = Process32NextW(snapshot, &entry)) {
        for (const wchar_t* exe : {L"echovr.exe", L"echovr_openxr.exe", L"echoarena.exe", L"echocombat.exe"}) {
            found = found || (_wcsicmp(entry.szExeFile, exe) == 0 && !has_ended(entry.th32ProcessID));
        }
    }
    CloseHandle(snapshot);
    return found;
}

// `dir` need not exist yet: its nearest existing parent answers.
std::uint64_t available_bytes(fs::path dir) {
    ULARGE_INTEGER available{};
    while (!GetDiskFreeSpaceExW(dir.c_str(), &available, nullptr, nullptr)) {
        if (!dir.has_relative_path()) return 0;
        dir = dir.parent_path();
    }
    return available.QuadPart;
}

}  // namespace

fs::path plugins_dir(const fs::path& bin) { return bin / L"plugins"; }
fs::path version_dir(const fs::path& bin, std::string_view version) { return plugins_dir(bin) / L"versions" / path_from_utf8(version); }

HidDll hid_dll_owner(const fs::path& bin) {
    const fs::path file = bin / kLoaderDll;
    if (GetFileAttributesW(file.c_str()) == INVALID_FILE_ATTRIBUTES) return HidDll::None;
    const std::string bytes = read_file(file, 64ull << 20).value_or("");
    // Their exports. evr-runtime.dll holds the EvrUpdate names too, but never the system hid.dll's.
    const bool theirs = contains_name(bytes, "EvrUpdateStatus") && contains_name(bytes, "EvrUpdateBootOk") && contains_name(bytes, "HidD_GetAttributes");
    return theirs ? HidDll::EvrRuntime : HidDll::Other;
}

bool has_nevr(const fs::path& bin) { return product_name(bin / L"BugSplat64.dll") == "nEVR runtime"; }

std::optional<LoaderState> parse_state(std::string_view json) {
    const Doc doc = parse_object(json);
    if (!doc) return std::nullopt;
    yyjson_val* root = yyjson_doc_get_root(doc.get());
    LoaderState state;
    state.installed = version_of(yyjson_obj_get(root, "installed"));
    state.pending = version_of(yyjson_obj_get(root, "pending"));
    state.boot_fails = static_cast<unsigned>(yyjson_get_uint(yyjson_obj_get(root, "boot_fails")));
    std::size_t index, count;
    yyjson_val* entry;
    yyjson_arr_foreach(yyjson_obj_get(root, "bad"), index, count, entry) {
        if (std::string version = version_of(entry); !version.empty()) state.bad.push_back(std::move(version));
    }
    return state;
}

std::string new_state(std::string_view version) {
    return "{\"installed\":\"" + std::string(version) +
           "\",\"skipped\":null,\"pending\":null,\"last_good\":null,\"boot_fails\":0,\"bad\":[],\"ok\":[]}\n";
}

std::string choose_version(std::string_view json, std::string_view version) {
    const Doc doc = parse_object(json);
    if (!doc) return {};
    const std::unique_ptr<yyjson_mut_doc, MutDocFree> edited(yyjson_doc_mut_copy(doc.get(), nullptr));
    yyjson_mut_doc* d = edited.get();
    yyjson_mut_val* root = yyjson_mut_doc_get_root(d);
    yyjson_mut_obj_put(root, yyjson_mut_str(d, "installed"), yyjson_mut_strncpy(d, version.data(), version.size()));
    yyjson_mut_obj_put(root, yyjson_mut_str(d, "pending"), yyjson_mut_null(d));
    yyjson_mut_obj_put(root, yyjson_mut_str(d, "boot_fails"), yyjson_mut_uint(d, 0));
    std::size_t length = 0;
    const std::unique_ptr<char, TextFree> text(yyjson_mut_write(d, YYJSON_WRITE_PRETTY, &length));
    return text ? std::string(text.get(), length) : std::string();
}

Seams with_defaults(Seams seams) {
    if (!seams.fetch) seams.fetch = wininet_get;
    if (!seams.game_running) seams.game_running = any_game_running;
    if (!seams.free_bytes) seams.free_bytes = available_bytes;
    if (!seams.before_write) seams.before_write = [] {};
    return seams;
}

}  // namespace detail

namespace {

void check_version(Installed& found, bool hash_files, const Seams& seams) {
    const fs::path runtime = found.release_dir / L"evr-runtime.dll", map_loader = found.release_dir / path_from_utf8(kMapLoaderFile);
    if (!file_exists(found.release_dir / kManifestFile)) {
        if (!file_exists(runtime)) found.fault_files.push_back("evr-runtime.dll");
        if (!file_exists(map_loader)) found.fault_files.emplace_back(kMapLoaderFile);
        if (!found.fault_files.empty()) found.fault = Fault::FilesMissing;
        else found.own_build = sha256_bytes(sha256_file(found.bin / kLoaderDll) + sha256_file(runtime) + sha256_file(map_loader));
        return;
    }
    const auto envelope = read_file(found.release_dir / kManifestFile, kMaxManifestBytes);
    const ReleaseCheck check = verify_envelope(envelope.value_or(""), seams);
    if (!check.release || check.release->version != found.version) {
        const bool runtime_there = file_exists(runtime);
        found.fault = runtime_there ? Fault::Unsigned : Fault::FilesMissing;
        if (!runtime_there) found.fault_files = {"evr-runtime.dll"};
        return;
    }
    found.channel = check.release->channel;
    std::vector<std::string> missing, changed;
    for (const ReleaseFile& file : check.release->files) {
        const fs::path path = found.release_dir / path_from_utf8(file.path);
        std::error_code ec;
        const std::uintmax_t size = fs::file_size(path, ec);
        if (ec) missing.push_back(file.path);
        else if (size != file.size || (hash_files && sha256_file(path) != file.sha256)) changed.push_back(file.path);
    }
    if (!missing.empty()) found.fault = Fault::FilesMissing;
    else if (!changed.empty()) found.fault = Fault::FilesChanged;
    found.fault_files = missing.empty() ? std::move(changed) : std::move(missing);
}

}  // namespace

fs::path default_work_dir() {
    const fs::path root = app_data_root();
    return root.empty() ? fs::path() : root / L"evr";
}

fs::path default_playtest_dir() {
    const fs::path root = app_data_root();
    return root.empty() ? fs::path() : root / L"playtest";
}

Installed inspect(const fs::path& bin, bool hash_files) { return inspect(bin, hash_files, Seams{}); }

Installed inspect(const fs::path& bin, bool hash_files, const Seams& seams) {
    Installed found;
    found.bin = bin;
    found.maps_dir = plugins_dir(bin) / L"echomaps" / L"maps";
    found.log = plugins_dir(bin) / L"evr-runtime.log";

    if (const auto text = read_file(plugins_dir(bin) / L"state.json", kMaxManifestBytes)) {
        if (const auto loader = parse_state(*text)) {
            found.version = loader->installed;
            found.pending = loader->pending;
            found.failed_starts = loader->boot_fails;
            found.failed_versions = loader->bad;
        }
    }
    if (!found.version.empty()) found.release_dir = version_dir(bin, found.version);

    const HidDll hid = hid_dll_owner(bin);
    const bool nevr = has_nevr(bin);
    found.loader_known = hid == HidDll::EvrRuntime && sha256_file(bin / kLoaderDll) == seams.loader.sha256;
    if (hid == HidDll::Other) {
        found.state = State::ForeignHid;
        return found;
    }
    if (hid == HidDll::None && (nevr || found.version.empty())) {   // without hid.dll nothing of EVR-Runtime runs
        found.state = nevr ? State::OldRuntime : State::None;
        return found;
    }
    if (hid == HidDll::None) found.fault = Fault::LoaderMissing;
    else if (found.version.empty()) found.fault = Fault::NoActiveVersion;
    else check_version(found, hash_files, seams);
    const bool accepted = found.own_build.empty() || (seams.accepted_build && seams.accepted_build() == found.own_build);
    found.state = nevr ? State::Both : found.fault != Fault::None ? State::Damaged : accepted ? State::Ready : State::OwnBuild;
    return found;
}

namespace {
std::mutex  g_accepted_mutex;   // the runtime is looked at on worker threads
std::string g_accepted_build;
}  // namespace

void accept_own_build(std::string own_build) {
    const std::lock_guard lock(g_accepted_mutex);
    g_accepted_build = std::move(own_build);
}

std::string accepted_own_build() {
    const std::lock_guard lock(g_accepted_mutex);
    return g_accepted_build;
}

}  // namespace echo::evr
