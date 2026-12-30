#pragma once
// The files behind the compiled-module stores (dll_cache, so_cache). An entry is <digest><ext>, the
// module; <digest>.ok, its sha256, written last; and <digest>.lock while a process builds or evicts it.

#include <echo_contracts.hpp>

#include <chrono>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace echo::script::store {

std::string sha256_hex(std::string_view bytes);
std::string sha256_hex(std::span<const u8> bytes);

// The `.ok` record for a module, and the sha256 it names (absent when the record is malformed).
std::string sha_record(std::span<const u8> module);
std::optional<std::string> recorded_sha(std::string_view ok_text);

std::optional<std::string>     read_text(const std::filesystem::path&);
std::optional<std::vector<u8>> read_bytes(const std::filesystem::path&);

// Written beside the target and renamed over it, so a reader sees the old file or the new one.
bool replace_file(const std::filesystem::path& target, std::string_view text);
bool move_replacing(const std::filesystem::path& from, const std::filesystem::path& to);

std::filesystem::path entry_file(const std::filesystem::path& root, std::string_view digest, std::string_view ext);
u64                   file_size_or_zero(const std::filesystem::path&);

// `<key>.lock`, opened exclusively. The open handle is the lock: the OS drops it if the process dies.
// Exclusive opens also exclude other threads of the same process.
class EntryLock {
public:
    EntryLock() = default;
    explicit EntryLock(const std::filesystem::path& path);
    EntryLock(EntryLock&& other) noexcept;
    EntryLock& operator=(EntryLock&& other) noexcept;
    EntryLock(const EntryLock&) = delete;
    EntryLock& operator=(const EntryLock&) = delete;
    ~EntryLock();
    bool held() const noexcept;

private:
    void* handle_ = nullptr;
};

// Gives up after `wait`, or when a ScopedToolCancel of this thread is cancelled.
EntryLock wait_for_lock(const std::filesystem::path& path, std::chrono::milliseconds wait);

// The bytes of every module and `.ok` record in the store.
u64 store_bytes(const std::filesystem::path& root, std::string_view module_ext);

// Evicts least recently used entries (by `.ok` mtime) until the store fits max_bytes; skips any
// entry whose lock is held. Also clears orphaned modules and temp dirs no build owns.
void trim(const std::filesystem::path& root, std::string_view module_ext, u64 max_bytes);

}  // namespace echo::script::store
