#include "nevr_internal.hpp"

#include <windows.h>
#include <bcrypt.h>

#include <algorithm>
#include <cstdlib>
#include <ctime>

#pragma comment(lib, "bcrypt")

namespace echo::nevr {

Diagnostic blocking(std::string code, std::string message, std::string subject) {
    return Diagnostic{Severity::Blocking, std::move(code), std::move(message), std::move(subject), {}};
}

Status fail_status(std::string code, std::string message, std::string subject) {
    return Status({blocking(std::move(code), std::move(message), std::move(subject))});
}

std::string first_message(std::span<const Diagnostic> diags) {
    for (const auto& d : diags) {
        if (d.severity == Severity::Blocking) return d.message;
    }
    return diags.empty() ? std::string("failed") : diags.front().message;
}

Sha256 sha256_of(std::span<const std::uint8_t> bytes) {
    static BCRYPT_ALG_HANDLE algorithm = [] {
        BCRYPT_ALG_HANDLE handle = nullptr;
        if (BCryptOpenAlgorithmProvider(&handle, BCRYPT_SHA256_ALGORITHM, nullptr, 0) != 0) std::abort();
        return handle;
    }();
    BCRYPT_HASH_HANDLE hash = nullptr;
    if (BCryptCreateHash(algorithm, &hash, nullptr, 0, nullptr, 0, 0) != 0) std::abort();
    constexpr std::size_t kChunk = 1u << 30;
    for (std::size_t at = 0; at < bytes.size(); at += kChunk) {
        const std::size_t n = (std::min)(kChunk, bytes.size() - at);
        if (BCryptHashData(hash, const_cast<PUCHAR>(bytes.data() + at), static_cast<ULONG>(n), 0) != 0) std::abort();
    }
    Sha256 out{};
    if (BCryptFinishHash(hash, out.data(), static_cast<ULONG>(out.size()), 0) != 0) std::abort();
    BCryptDestroyHash(hash);
    return out;
}

std::string hex_lower(std::span<const std::uint8_t> bytes) {
    static constexpr char kDigits[] = "0123456789abcdef";
    std::string out;
    out.reserve(bytes.size() * 2);
    for (std::uint8_t b : bytes) {
        out.push_back(kDigits[b >> 4]);
        out.push_back(kDigits[b & 15]);
    }
    return out;
}

bool is_sha256_hex(std::string_view s) {
    if (s.size() != 64) return false;
    for (char c : s) {
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
    }
    return true;
}

std::optional<std::vector<std::uint8_t>> base64_decode(std::string_view text) {
    auto value_of = [](char c) -> int {
        if (c >= 'A' && c <= 'Z') return c - 'A';
        if (c >= 'a' && c <= 'z') return c - 'a' + 26;
        if (c >= '0' && c <= '9') return c - '0' + 52;
        if (c == '+') return 62;
        if (c == '/') return 63;
        return -1;
    };
    if (text.empty() || text.size() % 4 != 0) return std::nullopt;
    std::size_t padding = 0;
    if (text.back() == '=') padding = text[text.size() - 2] == '=' ? 2 : 1;
    std::vector<std::uint8_t> out;
    out.reserve(text.size() / 4 * 3);
    for (std::size_t i = 0; i < text.size(); i += 4) {
        const bool last = i + 4 == text.size();
        int v[4];
        for (int k = 0; k < 4; ++k) {
            const char c = text[i + k];
            const bool pad_slot = last && k >= 4 - static_cast<int>(padding);
            v[k] = pad_slot ? (c == '=' ? 0 : -1) : value_of(c);
            if (v[k] < 0) return std::nullopt;
        }
        const std::uint32_t group = (std::uint32_t(v[0]) << 18) | (std::uint32_t(v[1]) << 12) | (std::uint32_t(v[2]) << 6) | std::uint32_t(v[3]);
        out.push_back(std::uint8_t(group >> 16));
        if (!last || padding < 2) out.push_back(std::uint8_t(group >> 8));
        if (!last || padding < 1) out.push_back(std::uint8_t(group));
    }
    return out;
}

std::optional<std::array<std::uint32_t, 3>> parse_version(std::string_view s) {
    std::array<std::uint32_t, 3> parts{};
    std::size_t at = 0;
    for (int i = 0; i < 3; ++i) {
        const std::size_t start = at;
        std::uint64_t value = 0;
        while (at < s.size() && s[at] >= '0' && s[at] <= '9') {
            value = value * 10 + std::uint64_t(s[at] - '0');
            if (value > 0xFFFFFFFFull) return std::nullopt;
            ++at;
        }
        const std::size_t digits = at - start;
        if (digits == 0 || (digits > 1 && s[start] == '0')) return std::nullopt;
        parts[i] = static_cast<std::uint32_t>(value);
        if (i < 2) {
            if (at >= s.size() || s[at] != '.') return std::nullopt;
            ++at;
        }
    }
    if (at != s.size()) return std::nullopt;
    return parts;
}

bool is_utc_timestamp(std::string_view s) {
    static constexpr std::string_view kShape = "dddd-dd-ddTdd:dd:ddZ";
    if (s.size() != kShape.size()) return false;
    for (std::size_t i = 0; i < s.size(); ++i) {
        const bool digit = s[i] >= '0' && s[i] <= '9';
        if (kShape[i] == 'd' ? !digit : s[i] != kShape[i]) return false;
    }
    auto num = [&](std::size_t at, std::size_t n) {
        int v = 0;
        for (std::size_t i = 0; i < n; ++i) v = v * 10 + (s[at + i] - '0');
        return v;
    };
    const int year = num(0, 4), month = num(5, 2), day = num(8, 2);
    const int hour = num(11, 2), minute = num(14, 2), second = num(17, 2);
    if (month < 1 || month > 12 || day < 1 || hour > 23 || minute > 59 || second > 59) return false;
    static constexpr int kDays[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    const bool leap = (year % 4 == 0 && year % 100 != 0) || year % 400 == 0;
    return day <= kDays[month - 1] + (month == 2 && leap ? 1 : 0);
}

std::string utc_timestamp(std::chrono::system_clock::time_point t) {
    const std::time_t seconds = std::chrono::system_clock::to_time_t(t);
    std::tm utc{};
    gmtime_s(&utc, &seconds);
    char buf[32];
    std::strftime(buf, sizeof buf, "%Y-%m-%dT%H:%M:%SZ", &utc);
    return buf;
}

bool artifact_path_is_valid(std::string_view path, std::string_view version, std::string_view kind) {
    const std::string dir = "v" + std::string(version) + "/";
    const std::string prefix = dir + "nevr-runtime-v" + std::string(version) + "-";
    if (path.size() <= prefix.size() || path.substr(0, prefix.size()) != prefix) return false;
    const std::string_view name = path.substr(prefix.size());
    for (char c : name) {
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.' || c == '-')) return false;
    }
    if (kind == "windows-zip") return name == "windows.zip";
    return true;
}

Result<HttpResponse> seam_fetch(const TrustSeams& seams, std::string_view url, std::uint64_t max_bytes, bool follow_redirects,
                                std::string_view if_none_match) {
    if (seams.fetch) return seams.fetch(url, max_bytes, follow_redirects, if_none_match);
    return wininet_fetch(url, max_bytes, follow_redirects, if_none_match);
}

}  // namespace echo::nevr
