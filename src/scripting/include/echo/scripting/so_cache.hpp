#pragma once
// The Quest counterpart of dll_cache: compiled arm64 script modules, kept by the hash of everything
// that built them, so an export rebuilds only the graphs that changed. Same store rules: one build
// per key at a time through `<key>.lock` (which also excludes other threads), a build runs in its
// own temp dir, the module is renamed into the store and `<key>.ok` is written last, and a hit is
// re-hashed and elf_validated before it is returned.

#include <echo/scripting/build.hpp>

#include <atomic>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace echo::script {

struct ScriptSoKey {
    std::string        digest;   // sha256 hex; also the entry's file stem in the store
    NdkToolset         toolset;
    keys::MapScopedKey asset;
};

// sha256 over the compiled TU text, the toolset id "ndk-<version>-android<api>",
// script_so_build_recipe() and the module's file name.
std::string script_so_digest(std::string_view tu_text, std::string_view toolset_id, std::string_view recipe,
                             std::string_view so_file_name);

// <app data>\cache\scripts\android, beside the DLL store. Empty when LOCALAPPDATA is not set.
std::filesystem::path default_script_so_cache_root();

namespace detail {
// Test-only defects, each one a must-fail in quest_script_tests.
enum class ScriptSoCacheMutant { None, KeyIgnoresToolset, NoVerifyOnHit };
}  // namespace detail

class ScriptSoCache {
public:
    // Builds one TU in `work_dir` and returns the module's path. build_script_so in the product.
    using Builder = std::function<Result<std::filesystem::path>(const ScriptSoKey&, std::string_view tu,
                                                                const std::filesystem::path& work_dir)>;

    struct Options {
        std::filesystem::path       root;
        u64                         max_bytes = 512ull << 20;
        Builder                     builder;   // empty: build_script_so
        detail::ScriptSoCacheMutant mutant = detail::ScriptSoCacheMutant::None;
    };

    explicit ScriptSoCache(Options);
    ScriptSoCache(const ScriptSoCache&) = delete;
    ScriptSoCache& operator=(const ScriptSoCache&) = delete;

    // The editor's store at default_script_so_cache_root(), trimmed when first used.
    static ScriptSoCache& shared();

    ScriptSoKey key(std::string_view tu_text, const NdkToolset&, const keys::MapScopedKey& asset) const;

    // Safe to call from several threads; a second caller for a key being built waits for it and
    // takes the stored module.
    Result<std::vector<u8>> get_or_build(const ScriptSoKey&, std::string_view tu_text);

    std::filesystem::path so_path(const ScriptSoKey&) const;
    void                  trim();
    u64                   store_bytes() const;

    const std::filesystem::path& root() const noexcept { return options_.root; }

private:
    std::optional<std::vector<u8>> lookup(const ScriptSoKey&) const;

    Options          options_;
    std::atomic<u64> temp_serial_{};
};

}  // namespace echo::script
