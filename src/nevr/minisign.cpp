#include "nevr_internal.hpp"

#include <algorithm>
#include <cstdlib>

#include "monocypher-ed25519.h"
#include "monocypher.h"

namespace echo::nevr {

namespace {

// verifying-a-release.md "What you pin": K1 signs releases; K2 and KR are pinned ahead for a key change.
constexpr std::string_view kPinLines[][2] = {
    {"K1", "RWTA7pyFRwI9NPbeZVbRJxtiA0YsG3jolqhV8mxuCEP0AUb24092wkuy"},
    {"K2", "RWQ+cq9F86dyVc7yFNVU+YAVnSl5pJFun+A68lujJ1p3GsMb2v3vrK0F"},
    {"KR", "RWRBDKzhAOWXf+lhvvVo22yLwhwmABcky2IkqcvmLWtpG8Pm9/ux8dYx"},
};

std::vector<std::string_view> split_lines(std::string_view text) {
    std::vector<std::string_view> lines;
    while (!text.empty()) {
        const std::size_t end = text.find('\n');
        std::string_view line = text.substr(0, end);
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        lines.push_back(line);
        if (end == std::string_view::npos) break;
        text.remove_prefix(end + 1);
    }
    return lines;
}

bool equals_ignoring_case(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i) {
        auto lower = [](char c) { return c >= 'A' && c <= 'Z' ? char(c - 'A' + 'a') : c; };
        if (lower(a[i]) != lower(b[i])) return false;
    }
    return true;
}

}  // namespace

Result<PinnedKey> parse_minisign_public_key(std::string_view label, std::string_view base64_line) {
    const auto blob = base64_decode(base64_line);
    if (!blob || blob->size() != 42) {
        return fail<PinnedKey>("NEVR.PIN.MALFORMED", "The minisign public key " + std::string(label) + " is not 42 bytes of base64.");
    }
    if ((*blob)[0] != 'E' || (*blob)[1] != 'd') {
        return fail<PinnedKey>("NEVR.PIN.ALGORITHM", "The minisign public key " + std::string(label) + " is not an Ed25519 key.");
    }
    PinnedKey key;
    key.label = std::string(label);
    std::copy(blob->begin() + 2, blob->begin() + 10, key.key_id.begin());
    std::copy(blob->begin() + 10, blob->end(), key.public_key.begin());
    return key;
}

std::span<const PinnedKey> release_pins() {
    static const std::vector<PinnedKey> pins = [] {
        std::vector<PinnedKey> out;
        for (const auto& line : kPinLines) {
            auto key = parse_minisign_public_key(line[0], line[1]);
            if (!key.ok()) std::abort();
            out.push_back(key.value());
        }
        return out;
    }();
    return pins;
}

SigCheck verify_minisign(std::span<const std::uint8_t> file, std::string_view sig_text, std::span<const PinnedKey> pins,
                         std::span<const std::string> revoked_key_ids_hex, std::string* trusted_comment) {
    static constexpr std::string_view kUntrusted = "untrusted comment: ";
    static constexpr std::string_view kTrusted = "trusted comment: ";
    const auto lines = split_lines(sig_text);
    if (lines.size() < 4 || lines[0].substr(0, kUntrusted.size()) != kUntrusted
        || lines[2].substr(0, kTrusted.size()) != kTrusted) {
        return SigCheck::Malformed;
    }
    for (std::size_t i = 4; i < lines.size(); ++i) {
        if (!lines[i].empty()) return SigCheck::Malformed;
    }
    const auto blob = base64_decode(lines[1]);
    const auto global = base64_decode(lines[3]);
    if (!blob || blob->size() != 74 || !global || global->size() != 64) return SigCheck::Malformed;
    // "ED" is Ed25519 over BLAKE2b-512(file); legacy "Ed" signs the raw file and is refused.
    if ((*blob)[0] != 'E' || (*blob)[1] != 'D') return SigCheck::WrongAlgorithm;

    const std::span<const std::uint8_t> key_id(blob->data() + 2, 8);
    const std::span<const std::uint8_t> signature(blob->data() + 10, 64);
    const std::string key_id_hex = hex_lower(key_id);
    for (const auto& revoked : revoked_key_ids_hex) {
        if (equals_ignoring_case(revoked, key_id_hex)) return SigCheck::RevokedKey;
    }
    const PinnedKey* key = nullptr;
    for (const auto& pin : pins) {
        if (std::equal(pin.key_id.begin(), pin.key_id.end(), key_id.begin())) key = &pin;
    }
    if (!key) return SigCheck::UnknownKey;

    std::uint8_t digest[64];
    crypto_blake2b(digest, sizeof digest, file.data(), file.size());
    if (crypto_ed25519_check(signature.data(), key->public_key.data(), digest, sizeof digest) != 0) {
        return SigCheck::BadSignature;
    }
    const std::string_view comment = lines[2].substr(kTrusted.size());
    std::vector<std::uint8_t> signed_comment(signature.begin(), signature.end());
    signed_comment.insert(signed_comment.end(), comment.begin(), comment.end());
    if (crypto_ed25519_check(global->data(), key->public_key.data(), signed_comment.data(), signed_comment.size()) != 0) {
        return SigCheck::BadTrustedComment;
    }
    if (trusted_comment) *trusted_comment = std::string(comment);
    return SigCheck::Ok;
}

}  // namespace echo::nevr
