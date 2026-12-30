#include <echo/scripting/dll_cache.hpp>
#include <echo/foundation/primitives.hpp>

#include <echo/foundation/app_data.hpp>

#include "store_files.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <chrono>
#include <fstream>
#include <mutex>
#include <utility>

namespace echo::script {
namespace {

namespace fs = std::filesystem;

// Two compile-and-link timeouts plus slack: a build holding the lock longer than this has hung.
constexpr auto kLockWait = 2 * kCompilerTimeLimit + std::chrono::seconds(60);
// One entry is <digest>.dll, the module; <digest>.ok, its sha256 (and the host check), written last;
// <digest>.lock while a process builds or evicts it.
constexpr std::string_view kDll = ".dll";
constexpr std::string_view kOk = ".ok";
constexpr std::string_view kLock = ".lock";
constexpr std::string_view kHostCheckField = "hostcheck=pass";

Diagnostic refusal(std::string code, const ScriptDllKey& key, std::string message) {
    return {Severity::Blocking, std::move(code), std::move(message), key.asset.name, {}};
}

Diagnostic closed(const ScriptDllKey& key) {
    return refusal("SCR.CACHE.CLOSED", key, "The editor closed before this script was compiled.");
}

std::atomic<ScriptDllCache*> g_shared{nullptr};
std::atomic<bool>            g_shared_stopped{false};

using store::EntryLock;
using store::entry_file;
using store::read_bytes;
using store::read_text;
using store::recorded_sha;
using store::replace_file;
using store::sha256_hex;

EntryLock wait_for_lock(const fs::path& path) { return store::wait_for_lock(path, kLockWait); }

// GOALFLASH-V3 §4.7: the compile step's own time, appended to %ECHO_SCRIPT_BUILD_LOG% when set, one line per build:
// SCR.DLL.BUILT <map/graph> <tu bytes> <ms>
void note_build_time(const ScriptDllKey& key, std::size_t tu_bytes, std::chrono::steady_clock::duration took) {
    static const std::string log = [] {
        char path[MAX_PATH]{};
        const DWORD n = GetEnvironmentVariableA("ECHO_SCRIPT_BUILD_LOG", path, MAX_PATH);
        return n > 0 && n < MAX_PATH ? std::string(path, n) : std::string();
    }();
    if (log.empty()) return;
    static std::mutex append;
    const long long ms = std::chrono::duration_cast<std::chrono::milliseconds>(took).count();
    std::lock_guard lock(append);
    std::ofstream(log, std::ios::app | std::ios::binary)
        << "SCR.DLL.BUILT " << key.asset.name << ' ' << tu_bytes << ' ' << ms << '\n';
}

}  // namespace

std::string script_dll_digest(std::string_view tu_text, std::string_view toolset_version, std::string_view recipe,
                              std::string_view dll_file_name) {
    std::string input;
    input.reserve(tu_text.size() + recipe.size() + 128);
    for (const std::string_view field : {tu_text, std::string_view("msvc-"), toolset_version, recipe, dll_file_name}) {
        input += std::to_string(field.size());
        input += ':';
        input += field;
    }
    return sha256_hex(std::string_view(input));
}

fs::path default_script_cache_root() {
    const fs::path root = app_data_root();
    return root.empty() ? root : root / L"cache" / L"scripts";
}

ScriptDllCache::ScriptDllCache(Options options) : options_(std::move(options)) {
    const unsigned half = std::max(1u, std::thread::hardware_concurrency() / 2);
    workers_ = options_.workers != 0 ? options_.workers : std::min(2u, half);
}

ScriptDllCache::~ScriptDllCache() { stop(); }

void ScriptDllCache::stop() {
    std::vector<std::thread> workers;
    {
        std::lock_guard lock(mutex_);
        stopping_ = true;
        workers.swap(threads_);
    }
    wake_.notify_all();
    for (std::thread& t : workers) t.join();
}

ScriptDllCache& ScriptDllCache::shared() {
    static ScriptDllCache cache(Options{default_script_cache_root()});
    static const bool ready = [] {
        cache.trim();
        g_shared = &cache;
        if (g_shared_stopped) cache.stop();   // first used by a job that still ran at the close
        return true;
    }();
    (void)ready;
    return cache;
}

void ScriptDllCache::stop_shared() {
    g_shared_stopped = true;
    if (ScriptDllCache* const cache = g_shared) cache->stop();
}

ScriptDllKey ScriptDllCache::key(std::string_view tu_text, const MsvcToolset& toolset,
                                 const keys::MapScopedKey& asset) const {
    static const std::string recipe = script_build_recipe();
    const bool drop_toolset = options_.mutant == detail::ScriptCacheMutant::KeyIgnoresToolset;
    return {script_dll_digest(tu_text, drop_toolset ? std::string_view() : toolset.version, recipe,
                              script_dll_file_name(asset.hash)),
            toolset, asset};
}

fs::path ScriptDllCache::dll_path(const ScriptDllKey& key) const { return entry_file(options_.root, key.digest, kDll); }

std::optional<std::vector<u8>> ScriptDllCache::lookup(const ScriptDllKey& key, bool touch) const {
    if (options_.root.empty()) return std::nullopt;
    const fs::path ok = entry_file(options_.root, key.digest, kOk);
    const std::optional<std::string> ok_text = read_text(ok);
    if (!ok_text) return std::nullopt;
    const std::optional<std::string> sha = recorded_sha(*ok_text);
    std::optional<std::vector<u8>> bytes = read_bytes(dll_path(key));
    if (!sha || !bytes) return std::nullopt;
    if (options_.mutant != detail::ScriptCacheMutant::NoVerifyOnHit) {
        if (sha256_hex(*bytes) != *sha || !pe_validate(*bytes, key.asset.name).ok()) return std::nullopt;
    }
    if (touch && options_.mutant != detail::ScriptCacheMutant::NoTouchOnHit) {
        std::error_code ec;
        fs::last_write_time(ok, fs::file_time_type::clock::now(), ec);
    }
    return bytes;
}

std::shared_future<ScriptDllCache::Built> ScriptDllCache::submit(const ScriptDllKey& key, std::string tu_text) {
    const auto answered = [](Built built) {
        std::promise<Built> ready;
        ready.set_value(std::move(built));
        return ready.get_future().share();
    };
    if (std::optional<std::vector<u8>> hit = lookup(key, true)) return answered(Built(std::move(*hit)));
    std::lock_guard lock(mutex_);
    if (const auto running = in_flight_.find(key.digest); running != in_flight_.end()) return running->second;
    if (stopping_) return answered(Built(std::vector{closed(key)}));
    Job job{key, std::move(tu_text), {}};
    std::shared_future<Built> future = job.done.get_future().share();
    in_flight_.emplace(key.digest, future);
    queue_.push_back(std::move(job));
    if (threads_.size() < workers_) threads_.emplace_back(&ScriptDllCache::work, this);
    wake_.notify_one();
    return future;
}

ScriptDllCache::Built ScriptDllCache::get_or_build(const ScriptDllKey& key, std::string tu_text) {
    return submit(key, std::move(tu_text)).get();
}

void ScriptDllCache::work() {
    const ScopedToolCancel closing(stopping_);
    for (;;) {
        std::unique_lock lock(mutex_);
        wake_.wait(lock, [&] { return stopping_ || !queue_.empty(); });
        if (stopping_) {
            for (Job& left : queue_) {
                left.done.set_value(Built(std::vector{closed(left.key)}));
            }
            queue_.clear();
            return;
        }
        Job job = std::move(queue_.front());
        queue_.pop_front();
        const u64 serial = ++temp_serial_;
        lock.unlock();

        Built built = build(job.key, job.tu, serial);

        lock.lock();
        in_flight_.erase(job.key.digest);
        lock.unlock();
        job.done.set_value(std::move(built));
    }
}

ScriptDllCache::Built ScriptDllCache::build(const ScriptDllKey& key, const std::string& tu, u64 serial) {
    if (options_.root.empty()) {
        return std::vector{refusal("SCR.CACHE.NO_STORE", key,
                                   "LOCALAPPDATA is not set, so the editor has no folder to compile scripts in.")};
    }
    std::error_code ec;
    fs::create_directories(options_.root / "tmp", ec);
    EntryLock lock;
    if (options_.mutant != detail::ScriptCacheMutant::NoLock) {
        lock = wait_for_lock(entry_file(options_.root, key.digest, kLock));
        if (!lock.held()) {
            return std::vector{refusal(std::string(kScriptLocked), key,
                                       "Another editor has been compiling this script for over twenty minutes. Close "
                                       "other copies of the editor and export again.")};
        }
    }
    if (std::optional<std::vector<u8>> hit = lookup(key, true)) return std::move(*hit);

    const fs::path temp = options_.root / "tmp" /
                          (key.digest + "." + std::to_string(GetCurrentProcessId()) + "." + std::to_string(serial));
    fs::remove_all(temp, ec);
    const auto started = std::chrono::steady_clock::now();
    Result<BuiltScriptModule> made = build_script_dll(key.toolset, tu, key.asset, temp);
    note_build_time(key, tu.size(), std::chrono::steady_clock::now() - started);
    const auto discard_temp = [&] { fs::remove_all(temp, ec); };
    if (!made.has_value()) {
        discard_temp();
        std::vector<Diagnostic> why(made.diagnostics().begin(), made.diagnostics().end());
        return why;
    }
    std::optional<std::vector<u8>> bytes = read_bytes(made.value().dll);
    const fs::path stored = dll_path(key);
    const bool moved = bytes && MoveFileExW(made.value().dll.c_str(), stored.c_str(),
                                            MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
    const bool recorded = moved && replace_file(entry_file(options_.root, key.digest, kOk),
                                                store::sha_record(*bytes));
    discard_temp();
    if (!recorded) {
        return std::vector{refusal("SCR.CACHE.STORE", key,
                                   "The compiled script could not be stored in " + echo::path_utf8(options_.root) +
                                       ". Check that the disk is not full, then export again.")};
    }
    return std::move(*bytes);
}

bool ScriptDllCache::host_checked(const ScriptDllKey& key) const {
    const std::optional<std::string> ok = read_text(entry_file(options_.root, key.digest, kOk));
    return ok && ok->find(kHostCheckField) != std::string::npos;
}

Status ScriptDllCache::record_host_check(const ScriptDllKey& key) {
    const EntryLock                  lock = wait_for_lock(entry_file(options_.root, key.digest, kLock));
    const fs::path                   ok = entry_file(options_.root, key.digest, kOk);
    const std::optional<std::string> text = read_text(ok);
    const bool recorded = lock.held() && text &&
                          (text->find(kHostCheckField) != std::string::npos ||
                           replace_file(ok, *text + std::string(kHostCheckField) + "\n"));
    if (recorded) return Status{};
    return Status(std::vector{refusal("SCR.CACHE.STORE", key, "The script cache could not record the host check.")});
}

u64 ScriptDllCache::store_bytes() const { return store::store_bytes(options_.root, kDll); }

void ScriptDllCache::trim() { store::trim(options_.root, kDll, options_.max_bytes); }

}  // namespace echo::script
