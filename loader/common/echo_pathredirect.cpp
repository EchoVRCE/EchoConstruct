#include "echo_pathredirect.hpp"

#include "echo_pin.hpp"

namespace echo::loader {
namespace {

bool is_sep(char c) noexcept { return c == '/' || c == '\\'; }

char lower(char c) noexcept { return (c >= 'A' && c <= 'Z') ? static_cast<char>(c + 32) : c; }

std::size_t length(const char* s) noexcept {
    std::size_t n = 0;
    while (s[n] != '\0') ++n;
    return n;
}

// Case-insensitive compare of `s[at..at+n)` against a lowercase literal.
bool segment_is(const char* s, std::size_t at, std::size_t len, const char* lower_literal,
                std::size_t n) noexcept {
    if (at + n > len) return false;
    for (std::size_t i = 0; i < n; ++i) {
        if (lower(s[at + i]) != lower_literal[i]) return false;
    }
    return true;
}

// True when `s[at..at+16)` is the lowercase-hex spelling of `h`, matched case-insensitively.
bool hash_matches(const char* s, std::size_t at, std::size_t len, std::uint64_t h) noexcept {
    if (at + kPackageHashChars > len) return false;
    static constexpr char kHex[] = "0123456789abcdef";
    for (std::size_t i = 0; i < kPackageHashChars; ++i) {
        const unsigned nibble = static_cast<unsigned>((h >> ((kPackageHashChars - 1 - i) * 4)) & 0xFu);
        if (lower(s[at + i]) != kHex[nibble]) return false;
    }
    return true;
}

// The directory segment immediately before `at` must be `name`, and it must itself start the path or
// follow a separator -- so ".../mymanifests/<H>" is not mistaken for ".../manifests/<H>".
bool preceded_by_dir(const char* s, std::size_t len, std::size_t at, const char* name,
                     std::size_t n) noexcept {
    if (at < n + 1 || !is_sep(s[at - 1])) return false;
    const std::size_t start = at - 1 - n;
    if (!segment_is(s, start, len, name, n)) return false;
    return start == 0 || is_sep(s[start - 1]);
}

// `_%u` -- one or more decimal digits filling the rest of the path, within the range %u can print.
bool is_part_suffix(const char* s, std::size_t at, std::size_t len) noexcept {
    if (at >= len || s[at] != '_') return false;
    std::size_t i = at + 1;
    if (i >= len) return false;
    std::uint64_t value = 0;
    for (; i < len; ++i) {
        if (s[i] < '0' || s[i] > '9') return false;
        value = value * 10 + static_cast<std::uint64_t>(s[i] - '0');
        if (value > 0xFFFFFFFFull) return false;
    }
    return true;
}

// Appends with a hard cap; returns false the moment the result would not fit.
bool append(char* out, std::size_t cap, std::size_t& at, const char* s, std::size_t n) noexcept {
    if (at + n + 1 > cap) return false;
    for (std::size_t i = 0; i < n; ++i) out[at + i] = s[i];
    at += n;
    out[at] = '\0';
    return true;
}

}  // namespace

const char* redirect_outcome_name(RedirectOutcome o) noexcept {
    switch (o) {
        case RedirectOutcome::NotOurs:          return "not-ours";
        case RedirectOutcome::Manifest:         return "manifest";
        case RedirectOutcome::Package:          return "package";
        case RedirectOutcome::RefusedTooLong:   return "refused-too-long";
        case RedirectOutcome::RefusedStockHash: return "refused-stock-hash";
        case RedirectOutcome::RefusedBadConfig: return "refused-bad-config";
    }
    return "unknown";
}

bool is_stock_package_hash(std::uint64_t h) noexcept {
    return h == kStockPackageManifest || h == kStockPackageManifestPlat;
}

RedirectOutcome redirect_package_path(const RedirectConfig& cfg, const char* path, char* out,
                                      std::size_t out_cap) noexcept {
    if (path == nullptr || out == nullptr || out_cap == 0) return RedirectOutcome::NotOurs;

    const std::size_t len = length(path);
    if (len < kPackageHashChars) return RedirectOutcome::NotOurs;

    // Find where our hash could start: it is always the last path segment's first 16 characters.
    std::size_t leaf = len;
    while (leaf > 0 && !is_sep(path[leaf - 1])) --leaf;
    if (!hash_matches(path, leaf, len, cfg.package_hash)) return RedirectOutcome::NotOurs;

    const std::size_t after_hash = leaf + kPackageHashChars;
    const char* dir = nullptr;
    RedirectOutcome kind{};
    if (after_hash == len && preceded_by_dir(path, len, leaf, "manifests", 9)) {
        dir  = "manifests";
        kind = RedirectOutcome::Manifest;
    } else if (is_part_suffix(path, after_hash, len) && preceded_by_dir(path, len, leaf, "packages", 8)) {
        dir  = "packages";
        kind = RedirectOutcome::Package;
    } else {
        return RedirectOutcome::NotOurs;
    }

    // Only now that the path is provably ours do the configuration refusals matter.
    if (is_stock_package_hash(cfg.package_hash)) return RedirectOutcome::RefusedStockHash;
    if (cfg.stage_root == nullptr || cfg.stage_root[0] == '\0' || cfg.platform == nullptr ||
        cfg.platform[0] == '\0') {
        return RedirectOutcome::RefusedBadConfig;
    }

    const std::size_t cap = out_cap < kEnginePathChars ? out_cap : kEnginePathChars;
    std::size_t at = 0;
    const bool fits = append(out, cap, at, cfg.stage_root, length(cfg.stage_root)) &&
                      append(out, cap, at, "/", 1) &&
                      append(out, cap, at, cfg.platform, length(cfg.platform)) &&
                      append(out, cap, at, "/", 1) &&
                      append(out, cap, at, dir, length(dir)) &&
                      append(out, cap, at, "/", 1) &&
                      append(out, cap, at, path + leaf, len - leaf);
    if (!fits) {
        out[0] = '\0';
        return RedirectOutcome::RefusedTooLong;
    }
    return kind;
}

}  // namespace echo::loader
