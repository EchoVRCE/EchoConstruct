#include <echo/scripting/so_cache.hpp>
#include <echo/foundation/primitives.hpp>

#include <echo/scripting/dll_cache.hpp>

#include "store_files.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <chrono>
#include <utility>

namespace echo::script {
namespace {

namespace fs = std::filesystem;

// One NDK compile-and-link plus slack: a build holding the lock longer than this has hung.
constexpr auto kLockWait = kCompilerTimeLimit + std::chrono::seconds(60);
constexpr std::string_view kSo = ".so";
constexpr std::string_view kOk = ".ok";
constexpr std::string_view kLock = ".lock";

Diagnostic refusal(std::string code, const ScriptSoKey& key, std::string message) {
    return {Severity::Blocking, std::move(code), std::move(message), key.asset.name, {}};
}

Result<fs::path> build_with_ndk(const ScriptSoKey& key, std::string_view tu, const fs::path& work_dir) {
    Result<BuiltScriptSo> built = build_script_so(key.toolset, tu, key.asset, work_dir);
    if (!built.has_value()) return std::vector<Diagnostic>(built.diagnostics().begin(), built.diagnostics().end());
    return built.value().so;
}

}  // namespace

std::string script_so_digest(std::string_view tu_text, std::string_view toolset_id, std::string_view recipe,
                             std::string_view so_file_name) {
    std::string input;
    input.reserve(tu_text.size() + recipe.size() + 128);
    for (const std::string_view field : {tu_text, toolset_id, recipe, so_file_name}) {
        input += std::to_string(field.size());
        input += ':';
        input += field;
    }
    return store::sha256_hex(std::string_view(input));
}

fs::path default_script_so_cache_root() {
    const fs::path root = default_script_cache_root();
    return root.empty() ? root : root / L"android";
}

ScriptSoCache::ScriptSoCache(Options options) : options_(std::move(options)) {
    if (!options_.builder) options_.builder = build_with_ndk;
}

ScriptSoCache& ScriptSoCache::shared() {
    static ScriptSoCache cache(Options{default_script_so_cache_root()});
    static const bool trimmed = (cache.trim(), true);
    (void)trimmed;
    return cache;
}

ScriptSoKey ScriptSoCache::key(std::string_view tu_text, const NdkToolset& toolset,
                               const keys::MapScopedKey& asset) const {
    static const std::string recipe = script_so_build_recipe();
    const bool drop_toolset = options_.mutant == detail::ScriptSoCacheMutant::KeyIgnoresToolset;
    const std::string toolset_id =
        drop_toolset ? std::string() : "ndk-" + toolset.version + "-android" + std::to_string(toolset.api);
    return {script_so_digest(tu_text, toolset_id, recipe, script_so_file_name(asset.hash)), toolset, asset};
}

fs::path ScriptSoCache::so_path(const ScriptSoKey& key) const { return store::entry_file(options_.root, key.digest, kSo); }

std::optional<std::vector<u8>> ScriptSoCache::lookup(const ScriptSoKey& key) const {
    if (options_.root.empty()) return std::nullopt;
    const fs::path                   ok = store::entry_file(options_.root, key.digest, kOk);
    const std::optional<std::string> ok_text = store::read_text(ok);
    if (!ok_text) return std::nullopt;
    const std::optional<std::string> sha = store::recorded_sha(*ok_text);
    std::optional<std::vector<u8>>   bytes = store::read_bytes(so_path(key));
    if (!sha || !bytes) return std::nullopt;
    if (options_.mutant != detail::ScriptSoCacheMutant::NoVerifyOnHit) {
        if (store::sha256_hex(*bytes) != *sha || !elf_validate(*bytes, key.asset.name).ok()) return std::nullopt;
    }
    std::error_code ec;
    fs::last_write_time(ok, fs::file_time_type::clock::now(), ec);
    return bytes;
}

Result<std::vector<u8>> ScriptSoCache::get_or_build(const ScriptSoKey& key, std::string_view tu_text) {
    if (std::optional<std::vector<u8>> hit = lookup(key)) return std::move(*hit);
    if (options_.root.empty()) {
        return std::vector{refusal("SCR.CACHE.NO_STORE", key,
                                   "LOCALAPPDATA is not set, so the editor has no folder to build Quest scripts in.")};
    }
    std::error_code ec;
    fs::create_directories(options_.root / "tmp", ec);
    const store::EntryLock lock = store::wait_for_lock(store::entry_file(options_.root, key.digest, kLock), kLockWait);
    if (!lock.held()) {
        return std::vector{refusal(std::string(kScriptLocked), key,
                                   "Another editor has been building this Quest script for over ten minutes. Close "
                                   "other copies of the editor and export again.")};
    }
    if (std::optional<std::vector<u8>> hit = lookup(key)) return std::move(*hit);

    const fs::path temp = options_.root / "tmp" /
                          (key.digest + "." + std::to_string(GetCurrentProcessId()) + "." + std::to_string(++temp_serial_));
    fs::remove_all(temp, ec);
    const auto discard_temp = [&] { fs::remove_all(temp, ec); };
    Result<fs::path> made = options_.builder(key, tu_text, temp);
    if (!made.has_value()) {
        discard_temp();
        return std::vector<Diagnostic>(made.diagnostics().begin(), made.diagnostics().end());
    }
    std::optional<std::vector<u8>> bytes = store::read_bytes(made.value());
    if (bytes) {
        if (const Status valid = elf_validate(*bytes, key.asset.name); !valid.ok()) {
            discard_temp();
            return std::vector<Diagnostic>(valid.diagnostics().begin(), valid.diagnostics().end());
        }
    }
    const bool moved = bytes && store::move_replacing(made.value(), so_path(key));
    const bool recorded =
        moved && store::replace_file(store::entry_file(options_.root, key.digest, kOk), store::sha_record(*bytes));
    discard_temp();
    if (!recorded) {
        return std::vector{refusal("SCR.CACHE.STORE", key,
                                   "The built Quest script could not be stored in " + echo::path_utf8(options_.root) +
                                       ". Check that the disk is not full, then export again.")};
    }
    return std::move(*bytes);
}

void ScriptSoCache::trim() { store::trim(options_.root, kSo, options_.max_bytes); }

u64 ScriptSoCache::store_bytes() const { return store::store_bytes(options_.root, kSo); }

}  // namespace echo::script
