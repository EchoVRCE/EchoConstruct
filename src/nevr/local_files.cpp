#include "local_internal.hpp"

#include <windows.h>
#include <bcrypt.h>

#include <chrono>
#include <cstdio>
#include <ctime>
#include <memory>

namespace echo::nevr::detail {

Diagnostic refusal(std::string code, std::string message, std::string subject) {
    return Diagnostic{Severity::Blocking, "NEVR." + code, std::move(message), std::move(subject), {}};
}

Status refused(std::string code, std::string message, std::string subject) {
    return Status({refusal(std::move(code), std::move(message), std::move(subject))});
}

std::string first_message(const Status& s) {
    for (const Diagnostic& d : s.diagnostics()) {
        if (d.severity == Severity::Blocking) return d.message;
    }
    return {};
}

namespace {

struct FileHandle {
    HANDLE h = INVALID_HANDLE_VALUE;
    ~FileHandle() { if (h != INVALID_HANDLE_VALUE) CloseHandle(h); }
};

std::string hex_of(const unsigned char* bytes, std::size_t n) {
    static constexpr char kDigits[] = "0123456789abcdef";
    std::string out(n * 2, '0');
    for (std::size_t i = 0; i < n; ++i) {
        out[2 * i] = kDigits[bytes[i] >> 4];
        out[2 * i + 1] = kDigits[bytes[i] & 15];
    }
    return out;
}

class Sha256 {
public:
    Sha256() {
        if (BCryptOpenAlgorithmProvider(&alg_, BCRYPT_SHA256_ALGORITHM, nullptr, 0) == 0) {
            if (BCryptCreateHash(alg_, &hash_, nullptr, 0, nullptr, 0, 0) != 0) hash_ = nullptr;
        }
    }
    ~Sha256() {
        if (hash_) BCryptDestroyHash(hash_);
        if (alg_) BCryptCloseAlgorithmProvider(alg_, 0);
    }
    bool ok() const { return hash_ != nullptr; }
    bool update(const void* data, ULONG n) {
        return BCryptHashData(hash_, static_cast<PUCHAR>(const_cast<void*>(data)), n, 0) == 0;
    }
    std::string finish() {
        unsigned char digest[32];
        if (BCryptFinishHash(hash_, digest, sizeof digest, 0) != 0) return {};
        return hex_of(digest, sizeof digest);
    }
private:
    BCRYPT_ALG_HANDLE  alg_ = nullptr;
    BCRYPT_HASH_HANDLE hash_ = nullptr;
};

std::string win_error_text(DWORD code) {
    return "Windows error " + std::to_string(code);
}

}  // namespace

Result<std::string> sha256_file(const fs::path& path) {
    FileHandle file;
    file.h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                         OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (file.h == INVALID_HANDLE_VALUE) {
        return std::vector{refusal("READ", "could not open the file (" + win_error_text(GetLastError()) + ")", path_utf8(path))};
    }
    Sha256 hash;
    if (!hash.ok()) return std::vector{refusal("SHA256", "the SHA-256 provider is unavailable", path_utf8(path))};
    std::vector<char> buffer(1 << 20);
    for (;;) {
        DWORD got = 0;
        if (!ReadFile(file.h, buffer.data(), static_cast<DWORD>(buffer.size()), &got, nullptr)) {
            return std::vector{refusal("READ", "could not read the file (" + win_error_text(GetLastError()) + ")", path_utf8(path))};
        }
        if (got == 0) break;
        if (!hash.update(buffer.data(), got)) return std::vector{refusal("SHA256", "hashing failed", path_utf8(path))};
    }
    return hash.finish();
}

std::string sha256_bytes(std::string_view bytes) {
    Sha256 hash;
    if (!hash.ok() || !hash.update(bytes.data(), static_cast<ULONG>(bytes.size()))) return {};
    return hash.finish();
}

std::string sha256_or_empty(const fs::path& path) {
    Result<std::string> sha = sha256_file(path);
    return sha.has_value() ? sha.value() : std::string();
}

bool file_exists(const fs::path& path) {
    const DWORD attributes = GetFileAttributesW(path.c_str());
    return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

namespace {

std::string version_string(const std::vector<unsigned char>& info, const wchar_t* lang_cp, const wchar_t* key) {
    const std::wstring query = std::wstring(L"\\StringFileInfo\\") + lang_cp + L"\\" + key;
    void* value = nullptr;
    UINT  chars = 0;
    if (!VerQueryValueW(info.data(), query.c_str(), &value, &chars) || value == nullptr || chars == 0) return {};
    std::wstring text(static_cast<const wchar_t*>(value), chars);
    while (!text.empty() && text.back() == L'\0') text.pop_back();
    std::string out = path_utf8(fs::path(text));
    return out;
}

}  // namespace

FileFacts file_facts(const fs::path& path) {
    FileFacts facts;
    if (!file_exists(path)) return facts;
    facts.present = true;
    facts.sha256 = sha256_or_empty(path);
    DWORD      ignored = 0;
    const DWORD size = GetFileVersionInfoSizeW(path.c_str(), &ignored);
    if (size == 0) return facts;
    std::vector<unsigned char> info(size);
    if (!GetFileVersionInfoW(path.c_str(), 0, size, info.data())) return facts;
    struct LangCodePage { WORD lang, code_page; };
    LangCodePage* pages = nullptr;
    UINT          bytes = 0;
    std::vector<std::wstring> candidates;
    if (VerQueryValueW(info.data(), L"\\VarFileInfo\\Translation", reinterpret_cast<void**>(&pages), &bytes) && pages) {
        for (UINT i = 0; i < bytes / sizeof(LangCodePage); ++i) {
            wchar_t name[16];
            std::swprintf(name, 16, L"%04x%04x", pages[i].lang, pages[i].code_page);
            candidates.emplace_back(name);
        }
    }
    candidates.emplace_back(L"040904b0");
    candidates.emplace_back(L"040904e4");
    for (const std::wstring& lang_cp : candidates) {
        facts.product_name = version_string(info, lang_cp.c_str(), L"ProductName");
        if (facts.product_name.empty()) continue;
        facts.product_version = version_string(info, lang_cp.c_str(), L"ProductVersion");
        break;
    }
    return facts;
}

Result<std::string> read_text(const fs::path& path) {
    FileHandle file;
    file.h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                         OPEN_EXISTING, 0, nullptr);
    if (file.h == INVALID_HANDLE_VALUE) {
        return std::vector{refusal("READ", "could not open the file (" + win_error_text(GetLastError()) + ")", path_utf8(path))};
    }
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(file.h, &size) || size.QuadPart > (64ll << 20)) {
        return std::vector{refusal("READ", "the file is unreadable or larger than 64 MB", path_utf8(path))};
    }
    std::string text(static_cast<std::size_t>(size.QuadPart), '\0');
    DWORD got = 0;
    if (!text.empty() && (!ReadFile(file.h, text.data(), static_cast<DWORD>(text.size()), &got, nullptr) || got != text.size())) {
        return std::vector{refusal("READ", "could not read the file", path_utf8(path))};
    }
    return text;
}

Status write_file_atomic(const fs::path& target, std::string_view bytes) {
    std::error_code ec;
    fs::create_directories(target.parent_path(), ec);
    fs::path tmp = target;
    tmp += L".echoconstruct.tmp";
    {
        FileHandle file;
        file.h = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file.h == INVALID_HANDLE_VALUE) {
            return refused("WRITE", "could not create the file (" + win_error_text(GetLastError()) + ")", path_utf8(tmp));
        }
        DWORD put = 0;
        if (!WriteFile(file.h, bytes.data(), static_cast<DWORD>(bytes.size()), &put, nullptr) || put != bytes.size() ||
            !FlushFileBuffers(file.h)) {
            const DWORD code = GetLastError();
            CloseHandle(file.h);
            file.h = INVALID_HANDLE_VALUE;
            DeleteFileW(tmp.c_str());
            return refused("WRITE", "could not write the file (" + win_error_text(code) + ")", path_utf8(tmp));
        }
    }
    if (!MoveFileExW(tmp.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        const DWORD code = GetLastError();
        DeleteFileW(tmp.c_str());
        return refused("WRITE", "could not replace the file (" + win_error_text(code) + ")", path_utf8(target));
    }
    return {};
}

Status copy_verified(const fs::path& from, const fs::path& to, std::string_view sha256) {
    std::error_code ec;
    fs::create_directories(to.parent_path(), ec);
    fs::path tmp = to;
    tmp += L".echoconstruct.tmp";
    if (!CopyFileW(from.c_str(), tmp.c_str(), FALSE)) {
        return refused("COPY", "could not copy " + path_utf8(from) + " (" + win_error_text(GetLastError()) + ")", path_utf8(to));
    }
    SetFileAttributesW(tmp.c_str(), FILE_ATTRIBUTE_NORMAL);
    const Result<std::string> copied = sha256_file(tmp);
    if (!copied.has_value() || copied.value() != sha256) {
        DeleteFileW(tmp.c_str());
        return refused("COPY_VERIFY", "the copy of " + path_utf8(from) + " does not have the expected SHA-256", path_utf8(to));
    }
    if (!MoveFileExW(tmp.c_str(), to.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        const DWORD code = GetLastError();
        DeleteFileW(tmp.c_str());
        return refused("COPY", "could not place the copy (" + win_error_text(code) + ")", path_utf8(to));
    }
    return {};
}

bool delete_file(const fs::path& path) {
    return DeleteFileW(path.c_str()) != 0;
}

std::map<std::string, std::string> parse_key_values(std::string_view text) {
    std::map<std::string, std::string> values;
    std::size_t at = 0;
    while (at < text.size()) {
        std::size_t end = text.find('\n', at);
        if (end == std::string_view::npos) end = text.size();
        std::string_view line = text.substr(at, end - at);
        at = end + 1;
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.remove_suffix(1);
        while (!line.empty() && line.front() == ' ') line.remove_prefix(1);
        if (line.empty() || line.front() == '#') continue;
        const std::size_t eq = line.find('=');
        if (eq == std::string_view::npos) continue;
        std::string_view key = line.substr(0, eq), value = line.substr(eq + 1);
        while (!key.empty() && key.back() == ' ') key.remove_suffix(1);
        while (!value.empty() && value.front() == ' ') value.remove_prefix(1);
        values.emplace(std::string(key), std::string(value));
    }
    return values;
}

std::string utc_stamp() {
    const std::time_t now = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
    std::tm utc{};
    gmtime_s(&utc, &now);
    char text[32];
    std::strftime(text, sizeof text, "%Y%m%dT%H%M%SZ", &utc);
    return text;
}

fs::path create_backup_dir(const fs::path& loader_root) {
    const fs::path base = loader_root / std::wstring(nevr_layout::kBackupDir);
    std::error_code ec;
    fs::create_directories(base, ec);
    const std::string stamp = utc_stamp();
    for (int n = 1; n < 1000; ++n) {
        const fs::path dir = base / path_from_utf8(n == 1 ? stamp : stamp + "-" + std::to_string(n));
        if (CreateDirectoryW(dir.c_str(), nullptr)) return dir;
        if (GetLastError() != ERROR_ALREADY_EXISTS) return {};
    }
    return {};
}

int compare_versions(std::string_view a, std::string_view b) {
    const auto next = [](std::string_view& s) -> unsigned long long {
        unsigned long long n = 0;
        while (!s.empty() && (s.front() < '0' || s.front() > '9')) s.remove_prefix(1);
        while (!s.empty() && s.front() >= '0' && s.front() <= '9') {
            n = n * 10 + static_cast<unsigned>(s.front() - '0');
            s.remove_prefix(1);
        }
        return n;
    };
    while (!a.empty() || !b.empty()) {
        const unsigned long long x = next(a), y = next(b);
        if (x != y) return x < y ? -1 : 1;
    }
    return 0;
}

fs::path old_echomaps_root(const fs::path& nevr_root) {
    if (nevr_root.empty()) return {};
    return nevr_root.parent_path().parent_path() / L"EchoMaps";
}

fs::path content_echomaps_root(const fs::path& nevr_root) {
    if (nevr_root.empty()) return {};
    return nevr_root / std::wstring(nevr_layout::kOldLoaderRootUnderNevrRoot);
}

}  // namespace echo::nevr::detail
