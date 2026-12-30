#pragma once
// I5 (SCRIPTING_V2_PLAN rev 2): compiled script modules, kept by the hash of everything that built
// them, so an export recompiles only the graphs that changed.
//
// Workers receive only an immutable TU string; nothing here reads a document. One build per key at
// a time: in-process through a shared future, across processes through `<key>.lock`. A build runs
// in its own temp dir, its DLL is renamed into the store and `<key>.ok` is written last, so a reader
// never sees a half-written module. A hit is re-hashed and pe_validated before it is returned.

#include <echo/scripting/build.hpp>

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <deque>
#include <filesystem>
#include <future>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace echo::script {

struct ScriptDllKey {
    std::string        digest;   // sha256 hex; also the entry's file stem in the store
    MsvcToolset        toolset;
    keys::MapScopedKey asset;
};

// sha256 over the compiled TU text (script_build_source's output, marker and prelude included), the
// toolset id "msvc-<version>", script_build_recipe() and the module's file name, which the linker
// writes into the DLL's export directory and debug path.
std::string script_dll_digest(std::string_view tu_text, std::string_view toolset_version,
                              std::string_view recipe, std::string_view dll_file_name);

// <app data>\cache\scripts (echo/foundation/app_data.hpp). Empty when LOCALAPPDATA is not set.
std::filesystem::path default_script_cache_root();

namespace detail {
// Test-only defects, each one a must-fail in script_dll_cache_tests.
enum class ScriptCacheMutant { None, NoLock, KeyIgnoresToolset, NoTouchOnHit, NoVerifyOnHit };
}  // namespace detail

class ScriptDllCache {
public:
    using Built = Result<std::vector<u8>>;

    struct Options {
        std::filesystem::path   root;
        u64                     max_bytes = 512ull << 20;
        unsigned                workers = 0;   // 0: min(2, half the cores)
        detail::ScriptCacheMutant  mutant = detail::ScriptCacheMutant::None;
    };

    explicit ScriptDllCache(Options);
    ~ScriptDllCache();
    ScriptDllCache(const ScriptDllCache&) = delete;
    ScriptDllCache& operator=(const ScriptDllCache&) = delete;

    // The editor's store at default_script_cache_root(), trimmed when first used.
    static ScriptDllCache& shared();
    // Ends the shared store's running compiler and joins its workers; from then on a miss answers SCR.CACHE.CLOSED.
    // Called before exit(): a worker joined from a static destructor can hang on the CRT's exit lock.
    static void stop_shared();

    ScriptDllKey key(std::string_view tu_text, const MsvcToolset&, const keys::MapScopedKey& asset) const;

    // A hit returns at once; a miss queues a compile on the cache's workers. A second request for a
    // key already building shares the first one's future.
    std::shared_future<Built> submit(const ScriptDllKey&, std::string tu_text);
    Built get_or_build(const ScriptDllKey&, std::string tu_text);

    std::filesystem::path dll_path(const ScriptDllKey&) const;
    // I8: the export's host check passed for this entry; recorded in `<key>.ok` so it runs once per key.
    bool   host_checked(const ScriptDllKey&) const;
    Status record_host_check(const ScriptDllKey&);

    // Evicts least recently used entries (by `.ok` mtime) until the store fits max_bytes; skips any
    // entry whose lock is held. Also clears orphaned DLLs and temp dirs no build owns.
    void trim();
    u64  store_bytes() const;

    const std::filesystem::path& root() const noexcept { return options_.root; }
    unsigned                     workers() const noexcept { return workers_; }

private:
    struct Job {
        ScriptDllKey        key;
        std::string         tu;
        std::promise<Built> done;
    };

    std::optional<std::vector<u8>> lookup(const ScriptDllKey&, bool touch) const;
    Built build(const ScriptDllKey&, const std::string& tu, u64 serial);
    void  work();
    void  stop();

    Options                                          options_;
    unsigned                                         workers_{};
    std::mutex                                       mutex_;
    std::condition_variable                          wake_;
    std::deque<Job>                                  queue_;
    std::map<std::string, std::shared_future<Built>> in_flight_;
    std::vector<std::thread>                         threads_;
    std::atomic<bool>                                stopping_{};
    u64                                              temp_serial_{};
};

}  // namespace echo::script
