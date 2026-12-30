#include "store_files.hpp"

#include <echo/foundation/primitives.hpp>
#include <echo/scripting/build.hpp>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <bcrypt.h>

#include <algorithm>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <thread>
#include <utility>

#pragma comment(lib, "bcrypt.lib")

namespace echo::script::store {
namespace {

namespace fs = std::filesystem;

constexpr std::string_view kShaField = "sha256 ";
constexpr std::string_view kOk = ".ok";
constexpr std::string_view kLock = ".lock";

}  // namespace

std::string sha256_hex(std::string_view bytes) {
    unsigned char digest[32]{};
    BCryptHash(BCRYPT_SHA256_ALG_HANDLE, nullptr, 0,
               reinterpret_cast<PUCHAR>(const_cast<char*>(bytes.data())), static_cast<ULONG>(bytes.size()), digest,
               sizeof digest);
    std::string hex;
    hex.reserve(64);
    char pair[3];
    for (const unsigned char b : digest) {
        std::snprintf(pair, sizeof pair, "%02x", b);
        hex += pair;
    }
    return hex;
}

std::string sha256_hex(std::span<const u8> bytes) {
    return sha256_hex(std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size()));
}

std::string sha_record(std::span<const u8> module) { return std::string(kShaField) + sha256_hex(module) + "\n"; }

std::optional<std::string> recorded_sha(std::string_view ok_text) {
    if (!ok_text.starts_with(kShaField) || ok_text.size() < kShaField.size() + 64) return std::nullopt;
    return std::string(ok_text.substr(kShaField.size(), 64));
}

std::optional<std::string> read_text(const fs::path& path) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return std::nullopt;
    return std::string((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
}

std::optional<std::vector<u8>> read_bytes(const fs::path& path) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return std::nullopt;
    return std::vector<u8>((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
}

bool replace_file(const fs::path& target, std::string_view text) {
    const fs::path temp = target.wstring() + L".tmp" + std::to_wstring(GetCurrentProcessId()) + L"_" +
                          std::to_wstring(GetCurrentThreadId());
    {
        std::ofstream f(temp, std::ios::binary | std::ios::trunc);
        f.write(text.data(), static_cast<std::streamsize>(text.size()));
        if (!f) return false;
    }
    if (move_replacing(temp, target)) return true;
    std::error_code ec;
    fs::remove(temp, ec);
    return false;
}

bool move_replacing(const fs::path& from, const fs::path& to) {
    return MoveFileExW(from.c_str(), to.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
}

fs::path entry_file(const fs::path& root, std::string_view digest, std::string_view ext) {
    std::string name(digest);
    name += ext;
    return root / name;
}

u64 file_size_or_zero(const fs::path& path) {
    std::error_code ec;
    const auto size = fs::file_size(path, ec);
    return ec ? 0 : static_cast<u64>(size);
}

EntryLock::EntryLock(const fs::path& path) {
    const HANDLE h = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE | DELETE, 0, nullptr, OPEN_ALWAYS,
                                 FILE_ATTRIBUTE_NORMAL | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
    handle_ = h == INVALID_HANDLE_VALUE ? nullptr : h;
}

EntryLock::EntryLock(EntryLock&& other) noexcept : handle_(std::exchange(other.handle_, nullptr)) {}

EntryLock& EntryLock::operator=(EntryLock&& other) noexcept {
    std::swap(handle_, other.handle_);
    return *this;
}

EntryLock::~EntryLock() {
    if (handle_) CloseHandle(handle_);
}

bool EntryLock::held() const noexcept { return handle_ != nullptr; }

EntryLock wait_for_lock(const fs::path& path, std::chrono::milliseconds wait) {
    const auto deadline = std::chrono::steady_clock::now() + wait;
    for (;;) {
        EntryLock lock(path);
        if (lock.held() || std::chrono::steady_clock::now() >= deadline || tool_cancelled()) return lock;
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
}

u64 store_bytes(const fs::path& root, std::string_view module_ext) {
    u64             total = 0;
    std::error_code ec;
    for (const fs::directory_entry& e : fs::directory_iterator(root, ec)) {
        const fs::path ext = e.path().extension();
        if (ext == kOk || ext == module_ext) total += file_size_or_zero(e.path());
    }
    return total;
}

void trim(const fs::path& root, std::string_view module_ext, u64 max_bytes) {
    if (root.empty()) return;
    struct Entry {
        fs::file_time_type used;
        u64                bytes{};
        std::string        digest;
    };
    std::vector<Entry>       entries;
    std::vector<std::string> orphans;
    u64                      total = 0;
    std::error_code          ec;
    for (const fs::directory_entry& e : fs::directory_iterator(root, ec)) {
        const fs::path    ext = e.path().extension();
        const std::string digest = echo::path_utf8(e.path().stem());
        if (ext == kOk) {
            const u64 bytes = file_size_or_zero(e.path()) + file_size_or_zero(entry_file(root, digest, module_ext));
            entries.push_back({e.last_write_time(ec), bytes, digest});
            total += bytes;
        } else if (ext == module_ext && !fs::exists(entry_file(root, digest, kOk), ec)) {
            orphans.push_back(digest);
        }
    }
    for (const std::string& digest : orphans) {
        const EntryLock lock(entry_file(root, digest, kLock));
        if (lock.held() && !fs::exists(entry_file(root, digest, kOk), ec)) fs::remove(entry_file(root, digest, module_ext), ec);
    }
    for (const fs::directory_entry& e : fs::directory_iterator(root / "tmp", ec)) {
        const std::string name = echo::path_utf8(e.path().filename());
        const EntryLock   lock(entry_file(root, name.substr(0, name.find('.')), kLock));
        if (lock.held()) fs::remove_all(e.path(), ec);
    }
    std::ranges::sort(entries, {}, &Entry::used);
    for (const Entry& e : entries) {
        if (total <= max_bytes) break;
        const EntryLock lock(entry_file(root, e.digest, kLock));
        if (!lock.held()) continue;
        fs::remove(entry_file(root, e.digest, kOk), ec);
        fs::remove(entry_file(root, e.digest, module_ext), ec);
        total -= e.bytes;
    }
}

}  // namespace echo::script::store
