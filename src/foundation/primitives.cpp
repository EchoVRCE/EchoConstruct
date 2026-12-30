#include <echo/foundation/primitives.hpp>
#include <echo/foundation/rad_fold.hpp>

#include <array>
#include <chrono>
#include <cstdio>
#include <share.h>
#include <system_error>
#include <thread>
#include <type_traits>
#include <utility>

namespace echo {

// The anchors rad_fold reproduces are asserted in tests/test_foundation.cpp.
Symbol64 rad_hash(std::string_view s) noexcept {
    return static_cast<Symbol64>(rad_fold(kRadFoldSeed, s));
}

u64 rad_hash_seeded(u64 seed, std::string_view s) noexcept { return rad_fold(seed, s); }

// SR-SORT-SIGNED64. The engine sorts nodeids as SIGNED 64-bit values; sorting them as unsigned
// reverses the two halves of the key space and the binary search that reads the table misses.
bool signed64_less(u64 a, u64 b) noexcept {
    return static_cast<std::int64_t>(a) < static_cast<std::int64_t>(b);
}

namespace {

static_assert(std::is_same_v<std::filesystem::path::value_type, wchar_t>, "paths are UTF-16 on Windows");

constexpr char32_t kReplacement = 0xFFFD;

void append_utf8(std::string& out, char32_t c) {
    if (c < 0x80) {
        out += static_cast<char>(c);
    } else if (c < 0x800) {
        out += static_cast<char>(0xC0 | (c >> 6));
        out += static_cast<char>(0x80 | (c & 0x3F));
    } else if (c < 0x10000) {
        out += static_cast<char>(0xE0 | (c >> 12));
        out += static_cast<char>(0x80 | ((c >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (c & 0x3F));
    } else {
        out += static_cast<char>(0xF0 | (c >> 18));
        out += static_cast<char>(0x80 | ((c >> 12) & 0x3F));
        out += static_cast<char>(0x80 | ((c >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (c & 0x3F));
    }
}

std::string utf8_of(std::wstring_view text) {
    std::string out;
    out.reserve(text.size());
    for (std::size_t i = 0; i < text.size(); ++i) {
        const char32_t unit = static_cast<char16_t>(text[i]);
        if (unit >= 0xD800 && unit < 0xDC00 && i + 1 < text.size()) {
            const char32_t low = static_cast<char16_t>(text[i + 1]);
            if (low >= 0xDC00 && low < 0xE000) {
                append_utf8(out, 0x10000 + ((unit - 0xD800) << 10) + (low - 0xDC00));
                ++i;
                continue;
            }
        }
        append_utf8(out, unit >= 0xD800 && unit < 0xE000 ? kReplacement : unit);
    }
    return out;
}

// One code point from the front of `text`, and how many bytes it took; a malformed, overlong or
// surrogate sequence is one byte of U+FFFD.
std::pair<char32_t, std::size_t> decode_utf8(std::string_view text) {
    const auto lead = static_cast<unsigned char>(text[0]);
    if (lead < 0x80) return {lead, 1};
    const std::size_t length = lead >= 0xF8 ? 0 : lead >= 0xF0 ? 4 : lead >= 0xE0 ? 3 : lead >= 0xC0 ? 2 : 0;
    if (length == 0 || length > text.size()) return {kReplacement, 1};
    char32_t c = lead & (0x7F >> length);
    for (std::size_t k = 1; k < length; ++k) {
        const auto next = static_cast<unsigned char>(text[k]);
        if ((next & 0xC0) != 0x80) return {kReplacement, 1};
        c = (c << 6) | (next & 0x3F);
    }
    constexpr char32_t kShortest[] = {0, 0, 0x80, 0x800, 0x10000};
    if (c < kShortest[length] || c > 0x10FFFF || (c >= 0xD800 && c < 0xE000)) return {kReplacement, 1};
    return {c, length};
}

}  // namespace

std::string path_utf8(const std::filesystem::path& path) { return utf8_of(path.native()); }

std::string generic_path_utf8(const std::filesystem::path& path) { return utf8_of(path.generic_wstring()); }

std::filesystem::path path_from_utf8(std::string_view text) { return std::filesystem::path(utf16_from_utf8(text)); }

std::wstring utf16_from_utf8(std::string_view text) {
    std::wstring wide;
    wide.reserve(text.size());
    while (!text.empty()) {
        const auto [c, used] = decode_utf8(text);
        text.remove_prefix(used);
        if (c < 0x10000) {
            wide += static_cast<wchar_t>(c);
        } else {
            wide += static_cast<wchar_t>(0xD800 + ((c - 0x10000) >> 10));
            wide += static_cast<wchar_t>(0xDC00 + ((c - 0x10000) & 0x3FF));
        }
    }
    return wide;
}

namespace fs_bytes {

Status write_all_bytes(const std::filesystem::path& path, std::span<const u8> bytes) {
    std::error_code ec;
    const std::filesystem::path parent = path.parent_path();
    if (!parent.empty()) std::filesystem::create_directories(parent, ec);

    std::FILE* handle = nullptr;
    if (::_wfopen_s(&handle, path.wstring().c_str(), L"wb") != 0 || handle == nullptr) {
        return Status({Diagnostic{Severity::Blocking, "FND.WRITE.OPEN",
                                  "Could not write the file; check that its folder exists and is not read-only, and that no other program has the file open: " + echo::path_utf8(path), echo::path_utf8(path), {}}});
    }
    const std::size_t written =
        bytes.empty() ? 0 : std::fwrite(bytes.data(), 1, bytes.size(), handle);
    const bool flushed = std::fclose(handle) == 0;
    if (written != bytes.size() || !flushed) {
        return Status({Diagnostic{Severity::Blocking, "FND.WRITE.SHORT",
                                  "Could not write the whole file; the disk may be full: " + echo::path_utf8(path), echo::path_utf8(path), {}}});
    }
    return Status{};
}

namespace {

Result<std::vector<u8>> read_all_bytes_once(const std::filesystem::path& path, unsigned long& open_error) {
    open_error = 0;
    // _SH_DENYNO, not _wfopen_s's deny-write default: a reader must never refuse, or be refused by, another
    // process that holds the file open for writing.
    std::FILE* handle = ::_wfsopen(path.c_str(), L"rb", _SH_DENYNO);
    if (handle == nullptr) {
        open_error = _doserrno;
        const std::string why = std::system_category().message(static_cast<int>(open_error));
        return Result<std::vector<u8>>(std::vector<Diagnostic>{
            Diagnostic{Severity::Blocking, "FND.READ.OPEN",
                       "cannot open for reading (" + why + "): " + echo::path_utf8(path), echo::path_utf8(path), {}}});
    }
    std::vector<u8> out;
    u8 buffer[64 * 1024];
    for (;;) {
        const std::size_t got = std::fread(buffer, 1, sizeof buffer, handle);
        out.insert(out.end(), buffer, buffer + got);
        if (got < sizeof buffer) break;
    }
    const bool failed = std::ferror(handle) != 0;
    std::fclose(handle);
    if (failed) {
        return Result<std::vector<u8>>(std::vector<Diagnostic>{
            Diagnostic{Severity::Blocking, "FND.READ.IO", "Could not read the whole file; the drive or a network or cloud folder may have gone away. Try again: " + echo::path_utf8(path),
                       echo::path_utf8(path), {}}});
    }
    return Result<std::vector<u8>>(std::move(out));
}

bool open_error_is_transient(unsigned long open_error) {
    constexpr unsigned long kAccessDenied = 5, kSharingViolation = 32, kLockViolation = 33;
    return open_error == kAccessDenied || open_error == kSharingViolation || open_error == kLockViolation;
}

}  // namespace

Result<std::vector<u8>> read_all_bytes(const std::filesystem::path& path) {
    unsigned long open_error = 0;
    return read_all_bytes_once(path, open_error);
}

Result<std::vector<u8>> read_all_bytes_retrying(const std::filesystem::path& path) {
    constexpr int kWaitsMs[] = {50, 100, 200, 400};
    unsigned long open_error = 0;
    Result<std::vector<u8>> bytes = read_all_bytes_once(path, open_error);
    for (const int wait_ms : kWaitsMs) {
        if (bytes.has_value() || !open_error_is_transient(open_error)) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(wait_ms));
        bytes = read_all_bytes_once(path, open_error);
    }
    return bytes;
}

Result<std::vector<u8>> read_bytes_from(const std::filesystem::path& path, std::uint64_t offset) {
    // _SH_DENYNO explicitly, not _wfopen_s's default: a caller polling a log another process is
    // actively appending to (LogTail) must be able to open it while that writer still holds it
    // open, the same access std::fstream's Microsoft-specific default share mode already gives.
    std::FILE* handle = ::_wfsopen(path.c_str(), L"rb", _SH_DENYNO);
    if (handle == nullptr) {
        return Result<std::vector<u8>>(std::vector<Diagnostic>{
            Diagnostic{Severity::Blocking, "FND.READ.OPEN",
                       "Could not open the file; check that it exists and that no other program has it locked: " + echo::path_utf8(path), echo::path_utf8(path), {}}});
    }
    if (::_fseeki64(handle, static_cast<std::int64_t>(offset), SEEK_SET) != 0) {
        std::fclose(handle);
        return Result<std::vector<u8>>(std::vector<u8>{});
    }
    std::vector<u8> out;
    u8 buffer[64 * 1024];
    for (;;) {
        const std::size_t got = std::fread(buffer, 1, sizeof buffer, handle);
        out.insert(out.end(), buffer, buffer + got);
        if (got < sizeof buffer) break;
    }
    const bool failed = std::ferror(handle) != 0;
    std::fclose(handle);
    if (failed) {
        return Result<std::vector<u8>>(std::vector<Diagnostic>{
            Diagnostic{Severity::Blocking, "FND.READ.IO", "Could not read the whole file; the drive or a network or cloud folder may have gone away. Try again: " + echo::path_utf8(path),
                       echo::path_utf8(path), {}}});
    }
    return Result<std::vector<u8>>(std::move(out));
}

}  // namespace fs_bytes
}  // namespace echo
