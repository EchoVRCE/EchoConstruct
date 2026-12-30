#include "evr_internal.hpp"

#include <windows.h>
#include <bcrypt.h>
#include <winioctl.h>

#include <algorithm>
#include <cstdlib>
#include <cstring>

#pragma comment(lib, "bcrypt")
#pragma comment(lib, "version")

namespace echo::evr::detail {

namespace {

struct Handle {
    HANDLE h = INVALID_HANDLE_VALUE;
    explicit Handle(HANDLE handle) : h(handle) {}
    ~Handle() { if (h != INVALID_HANDLE_VALUE) CloseHandle(h); }
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
    explicit operator bool() const { return h != INVALID_HANDLE_VALUE; }
};

HANDLE open_for_reading(const fs::path& path) {
    return CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                       FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
}

class Sha256 {
public:
    Sha256() {
        if (BCryptOpenAlgorithmProvider(&algorithm_, BCRYPT_SHA256_ALGORITHM, nullptr, 0) != 0 ||
            BCryptCreateHash(algorithm_, &hash_, nullptr, 0, nullptr, 0, 0) != 0) std::abort();
    }
    ~Sha256() {
        BCryptDestroyHash(hash_);
        BCryptCloseAlgorithmProvider(algorithm_, 0);
    }
    Sha256(const Sha256&) = delete;
    Sha256& operator=(const Sha256&) = delete;
    void add(const void* data, std::size_t size) {
        if (BCryptHashData(hash_, static_cast<PUCHAR>(const_cast<void*>(data)), static_cast<ULONG>(size), 0) != 0) std::abort();
    }
    std::string hex() {
        std::uint8_t digest[32];
        if (BCryptFinishHash(hash_, digest, sizeof digest, 0) != 0) std::abort();
        static constexpr char kDigits[] = "0123456789abcdef";
        std::string out;
        for (std::uint8_t b : digest) {
            out.push_back(kDigits[b >> 4]);
            out.push_back(kDigits[b & 15]);
        }
        return out;
    }
private:
    BCRYPT_ALG_HANDLE  algorithm_ = nullptr;
    BCRYPT_HASH_HANDLE hash_ = nullptr;
};

Problem write_failed(const fs::path& target, DWORD error = GetLastError()) {
    return problem(error == ERROR_DISK_FULL ? Reason::NoSpace : Reason::WriteFailed, target, "Windows error " + std::to_string(error));
}

Problem rename_over(const fs::path& from, const fs::path& to) {
    if (MoveFileExW(from.c_str(), to.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) return {};
    const Problem failed = write_failed(to);
    DeleteFileW(from.c_str());
    return failed;
}

void make_parent(const fs::path& target) {
    std::error_code ec;
    fs::create_directories(target.parent_path(), ec);
}

}  // namespace

std::string sha256_bytes(std::string_view bytes) {
    Sha256 hash;
    hash.add(bytes.data(), bytes.size());
    return hash.hex();
}

std::string sha256_file(const fs::path& path) {
    const Handle file(open_for_reading(path));
    if (!file) return {};
    Sha256 hash;
    std::vector<char> buffer(1 << 20);
    for (;;) {
        DWORD got = 0;
        if (!ReadFile(file.h, buffer.data(), static_cast<DWORD>(buffer.size()), &got, nullptr)) return {};
        if (got == 0) return hash.hex();
        hash.add(buffer.data(), got);
    }
}

std::optional<std::string> read_file(const fs::path& path, std::uint64_t max_bytes) {
    const Handle file(open_for_reading(path));
    LARGE_INTEGER size{};
    if (!file || !GetFileSizeEx(file.h, &size) || static_cast<std::uint64_t>(size.QuadPart) > max_bytes) return std::nullopt;
    std::string bytes(static_cast<std::size_t>(size.QuadPart), '\0');
    DWORD got = 0;
    if (!ReadFile(file.h, bytes.data(), static_cast<DWORD>(bytes.size()), &got, nullptr) || got != bytes.size()) return std::nullopt;
    return bytes;
}

bool file_exists(const fs::path& path) {
    const DWORD attributes = GetFileAttributesW(path.c_str());
    return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

bool is_link(const fs::path& path) {
    const DWORD attributes = GetFileAttributesW(path.c_str());
    return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
}

bool dir_writable(const fs::path& dir) {
    // Asks for the right without using it, so looking never writes.
    return static_cast<bool>(Handle(CreateFileW(dir.c_str(), FILE_ADD_FILE | FILE_ADD_SUBDIRECTORY,
                                                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                                                FILE_FLAG_BACKUP_SEMANTICS, nullptr)));
}

std::string product_name(const fs::path& path) {
    DWORD ignored = 0;
    const DWORD size = GetFileVersionInfoSizeW(path.c_str(), &ignored);
    std::vector<std::uint8_t> info(size);
    if (size == 0 || !GetFileVersionInfoW(path.c_str(), 0, size, info.data())) return {};
    struct Translation { WORD language, code_page; };
    Translation* translation = nullptr;
    UINT bytes = 0;
    if (!VerQueryValueW(info.data(), L"\\VarFileInfo\\Translation", reinterpret_cast<void**>(&translation), &bytes) ||
        bytes < sizeof(Translation)) return {};
    wchar_t query[64];
    swprintf_s(query, L"\\StringFileInfo\\%04x%04x\\ProductName", translation->language, translation->code_page);
    wchar_t* name = nullptr;
    UINT length = 0;
    if (!VerQueryValueW(info.data(), query, reinterpret_cast<void**>(&name), &length) || length == 0) return {};
    return path_utf8(fs::path(std::wstring(name, wcsnlen(name, length))));
}

fs::path temporary_name(const fs::path& target) {
    fs::path name = target;
    name += L".echoconstruct.tmp";
    return name;
}

Problem write_file(const fs::path& target, std::string_view bytes) {
    make_parent(target);
    const fs::path temporary = temporary_name(target);
    DWORD error = 0;
    {
        const Handle file(CreateFileW(temporary.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr));
        if (!file) return write_failed(temporary);
        DWORD put = 0;
        if (!WriteFile(file.h, bytes.data(), static_cast<DWORD>(bytes.size()), &put, nullptr) || put != bytes.size() ||
            !FlushFileBuffers(file.h)) error = GetLastError();
    }
    if (error != 0) {
        DeleteFileW(temporary.c_str());
        return write_failed(target, error);
    }
    return rename_over(temporary, target);
}

Problem copy_checked(const fs::path& from, const fs::path& to, std::string_view sha256) {
    make_parent(to);
    const fs::path temporary = temporary_name(to);
    if (!CopyFileW(from.c_str(), temporary.c_str(), FALSE)) {
        const Problem failed = write_failed(to);
        DeleteFileW(temporary.c_str());
        return failed;
    }
    SetFileAttributesW(temporary.c_str(), FILE_ATTRIBUTE_NORMAL);
    if (!sha256.empty() && sha256_file(temporary) != sha256) {
        DeleteFileW(temporary.c_str());
        return problem(Reason::WrongHash, from);
    }
    return rename_over(temporary, to);
}

bool delete_file(const fs::path& path) {
    if (DeleteFileW(path.c_str())) return true;
    if (GetLastError() != ERROR_ACCESS_DENIED) return false;
    SetFileAttributesW(path.c_str(), FILE_ATTRIBUTE_NORMAL);
    return DeleteFileW(path.c_str()) != 0;
}

bool make_junction(const fs::path& link, const fs::path& target) {
    // MOUNT_POINT_REPARSE_BUFFER, which only the driver kit declares.
    struct Header { DWORD tag; WORD data_length, reserved, name_offset, name_length, print_offset, print_length; };
    std::error_code ec;
    const std::wstring print = fs::absolute(target, ec).make_preferred().native();
    const std::wstring name = L"\\??\\" + print;
    const std::size_t name_bytes = name.size() * sizeof(wchar_t), print_bytes = print.size() * sizeof(wchar_t);
    const std::size_t names_bytes = name_bytes + print_bytes + 2 * sizeof(wchar_t);
    std::vector<std::uint8_t> buffer(sizeof(Header) + names_bytes);
    if (ec || buffer.size() > MAXIMUM_REPARSE_DATA_BUFFER_SIZE) return false;
    Header header{IO_REPARSE_TAG_MOUNT_POINT, static_cast<WORD>(8 + names_bytes), 0, 0, static_cast<WORD>(name_bytes),
                  static_cast<WORD>(name_bytes + sizeof(wchar_t)), static_cast<WORD>(print_bytes)};
    std::memcpy(buffer.data(), &header, sizeof header);
    std::memcpy(buffer.data() + sizeof header, name.data(), name_bytes);
    std::memcpy(buffer.data() + sizeof header + name_bytes + sizeof(wchar_t), print.data(), print_bytes);

    if (!CreateDirectoryW(link.c_str(), nullptr)) return false;
    bool made = false;
    {
        const Handle dir(CreateFileW(link.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
                                     FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
        DWORD returned = 0;
        made = dir && DeviceIoControl(dir.h, FSCTL_SET_REPARSE_POINT, buffer.data(), static_cast<DWORD>(buffer.size()), nullptr, 0,
                                      &returned, nullptr);
    }
    if (!made) RemoveDirectoryW(link.c_str());
    return made;
}

bool delete_link(const fs::path& path) {
    if (!is_link(path)) return false;
    const bool directory = (GetFileAttributesW(path.c_str()) & FILE_ATTRIBUTE_DIRECTORY) != 0;
    return (directory ? RemoveDirectoryW(path.c_str()) : DeleteFileW(path.c_str())) != 0;
}

bool delete_tree(const fs::path& dir, const fs::path& keep_file) {
    if (is_link(dir)) return delete_link(dir);
    std::vector<std::pair<fs::path, DWORD>> entries;
    WIN32_FIND_DATAW found;
    const HANDLE search = FindFirstFileW((dir / L"*").c_str(), &found);
    if (search == INVALID_HANDLE_VALUE) return GetLastError() == ERROR_PATH_NOT_FOUND || GetLastError() == ERROR_FILE_NOT_FOUND;
    do {
        const std::wstring_view name = found.cFileName;
        if (name != L"." && name != L"..") entries.emplace_back(dir / name, found.dwFileAttributes);
    } while (FindNextFileW(search, &found));
    FindClose(search);

    bool all = true;
    for (const auto& [path, attributes] : entries) {
        if (path == keep_file) continue;
        if (attributes & FILE_ATTRIBUTE_REPARSE_POINT) all &= delete_link(path);
        else if (attributes & FILE_ATTRIBUTE_DIRECTORY) all &= delete_tree(path, keep_file);
        else all &= delete_file(path);
    }
    const bool holds_kept = file_exists(keep_file) && keep_file.native().starts_with(dir.native());
    return all && (holds_kept || RemoveDirectoryW(dir.c_str()));
}

std::optional<std::vector<std::uint8_t>> base64_decode(std::string_view text) {
    if (text.empty() || text.size() % 4 != 0) return std::nullopt;
    const std::size_t padding = text.ends_with("==") ? 2 : text.ends_with("=") ? 1 : 0;
    text.remove_suffix(padding);
    static constexpr std::string_view kAlphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::vector<std::uint8_t> out;
    std::uint32_t bits = 0;
    int count = 0;
    for (char c : text) {
        const std::size_t value = kAlphabet.find(c);
        if (value == std::string_view::npos) return std::nullopt;
        bits = (bits << 6) | static_cast<std::uint32_t>(value);
        count += 6;
        if (count >= 8) {
            count -= 8;
            out.push_back(static_cast<std::uint8_t>(bits >> count));
        }
    }
    return out;
}

std::optional<std::array<std::uint32_t, 3>> parse_version(std::string_view text) {
    std::array<std::uint32_t, 3> parts{};
    for (std::size_t i = 0; i < parts.size(); ++i) {
        const std::string_view digits = text.substr(0, text.find('.'));
        if (digits.empty() || digits.size() > 6 || (digits.size() > 1 && digits.front() == '0')) return std::nullopt;
        for (char c : digits) {
            if (c < '0' || c > '9') return std::nullopt;
            parts[i] = parts[i] * 10 + static_cast<std::uint32_t>(c - '0');
        }
        text.remove_prefix(digits.size());
        if (i < 2) {
            if (text.empty()) return std::nullopt;
            text.remove_prefix(1);
        }
    }
    if (!text.empty()) return std::nullopt;
    return parts;
}

std::string lowered(std::string text) {
    for (char& c : text) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return text;
}

bool contains_name(std::string_view bytes, std::string_view name) {
    return bytes.find('\0' + std::string(name) + '\0') != std::string_view::npos;
}

}  // namespace echo::evr::detail
