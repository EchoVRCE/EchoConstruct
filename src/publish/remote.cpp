#include <echo/publish/remote.hpp>

#include <windows.h>
#include <bcrypt.h>

#include <algorithm>

#include <echo/foundation/work_counters.hpp>

#include "publish_internal.hpp"

namespace echo::publish {
namespace {

constexpr std::string_view kBlobPrefix = "blobs/sha256/";
constexpr std::string_view kSerialPrefix = "v1/maps/manifests/";
constexpr std::string_view kSerialSuffix = ".signed";

bool is_lower_hex(std::string_view s, std::size_t length) {
    return s.size() == length &&
           std::all_of(s.begin(), s.end(), [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
}

// The same spelling serial_key() writes: decimal, no leading zero.
bool is_serial_number(std::string_view s) {
    return !s.empty() && s.size() <= 20 && s.front() != '0' &&
           std::all_of(s.begin(), s.end(), [](char c) { return c >= '0' && c <= '9'; });
}

bool is_allowed_put_key(std::string_view key) {
    if (key.starts_with(kBlobPrefix)) return is_lower_hex(key.substr(kBlobPrefix.size()), 64);
    if (key.starts_with(kSerialPrefix) && key.ends_with(kSerialSuffix) &&
        key.size() > kSerialPrefix.size() + kSerialSuffix.size())
        return is_serial_number(key.substr(kSerialPrefix.size(), key.size() - kSerialPrefix.size() - kSerialSuffix.size()));
    return false;
}

std::optional<std::string> body_problem(const Body& body) {
    if (!body.file.empty() && !body.bytes.empty()) return "The body names both a file and bytes.";
    if (!is_lower_hex(body.sha256_hex, 64)) return "The body has no SHA-256 for x-amz-content-sha256.";
    if (std::all_of(body.md5.begin(), body.md5.end(), [](u8 b) { return b == 0; }))
        return "The body has no MD5 for Content-MD5.";
    return std::nullopt;
}

std::optional<std::array<u8, 16>> md5_of(std::span<const u8> bytes) {
    BCRYPT_ALG_HANDLE alg = nullptr;
    if (!BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(&alg, BCRYPT_MD5_ALGORITHM, nullptr, 0))) return std::nullopt;
    std::array<u8, 16> md5{};
    const NTSTATUS hashed = BCryptHash(alg, nullptr, 0, const_cast<PUCHAR>(bytes.data()), static_cast<ULONG>(bytes.size()),
                                       md5.data(), static_cast<ULONG>(md5.size()));
    BCryptCloseAlgorithmProvider(alg, 0);
    if (!BCRYPT_SUCCESS(hashed)) return std::nullopt;
    return md5;
}

Result<PutOutcome> ungated(std::string message, std::string_view key = kSignedManifestKey) {
    return detail::fail<PutOutcome>("PUBLISH.MANIFEST_UNGATED", std::move(message), std::string(key));
}

Result<PutOutcome> blobs_only_refusal(std::string_view key) {
    return detail::fail<PutOutcome>("PUBLISH.REMOTE_BLOBS_ONLY",
                                    "This upload sends pieces only; the manifest and its copies are never written by it.", std::string(key));
}

}  // namespace

ClosureProof::ClosureProof(std::string body_sha256, const void* remote, u64 blobs)
    : body_sha256_(std::move(body_sha256)), remote_(remote), blobs_(blobs) {}

void RemoteStore::restrict_to_blobs() noexcept {
    if (!perf::mutant("latch-off")) blobs_only_.store(true);
}

Result<PutOutcome> RemoteStore::put(std::string_view key, const Body& body, std::string_view content_type,
                                    std::string_view cache_control, const PutCondition& condition, const Transfer& transfer) {
    if (blobs_only_.load() && !(key.starts_with(kBlobPrefix) && is_lower_hex(key.substr(kBlobPrefix.size()), 64)))
        return blobs_only_refusal(key);
    if (key == kSignedManifestKey)
        return ungated("The manifest is written only by commit_manifest, after every blob it reaches is confirmed.");
    if (key.starts_with("guilds/"))
        return ungated("A guild's manifest is written only by commit_guild_manifest, after every blob it reaches is confirmed.", key);
    if (!is_allowed_put_key(key))
        return detail::fail<PutOutcome>("PUBLISH.STORE_KEY",
                                        "Only blobs/sha256/<hex> and v1/maps/manifests/<serial>.signed are uploaded.",
                                        std::string(key));
    if (auto problem = body_problem(body)) return detail::fail<PutOutcome>("PUBLISH.REMOTE_BODY", *problem, std::string(key));
    return do_put(key, body, content_type, cache_control, condition, transfer);
}

Result<PutOutcome> RemoteStore::commit_manifest(const ClosureProof& proof, std::span<const u8> signed_object,
                                                const PutCondition& condition) {
    if (blobs_only_.load()) return blobs_only_refusal(kSignedManifestKey);
    if (proof.remote_ != this) return ungated("The closure proof was made for another bucket.");
    std::string sig_text;
    std::vector<u8> manifest_body;
    if (!detail::split_signed_object(signed_object, &sig_text, &manifest_body))
        return ungated("The manifest object is not a signature, a \"--\" line and a body.");
    if (hex_of(detail::sha256_of(manifest_body)) != proof.body_sha256())
        return ungated("The closure proof was made for a different manifest body.");
    return put_manifest_object(kSignedManifestKey, signed_object, condition);
}

Result<PutOutcome> RemoteStore::commit_guild_manifest(const ClosureProof& proof, std::string_view guild, std::span<const u8> signed_object,
                                                      const PutCondition& condition) {
    const std::string key = guild_manifest_key(guild);
    if (blobs_only_.load()) return blobs_only_refusal(key);
    if (!is_valid_guild_id(guild)) return detail::fail<PutOutcome>("PUBLISH.GUILD", "The guild id is not valid.", std::string(guild));
    if (proof.remote_ != this) return ungated("The closure proof was made for another bucket.", key);
    std::string sig_text;
    std::vector<u8> guild_body;
    if (!detail::split_signed_object(signed_object, &sig_text, &guild_body))
        return ungated("The manifest object is not a signature, a \"--\" line and a body.", key);
    const auto channel_body = channel_body_of(guild_body, guild);
    // A removed guild's object lists no map, so it reaches no blob the proof would have to vouch for.
    const bool reaches_no_blob = lists_no_maps(guild_body);
    if (!channel_body && !(reaches_no_blob && perf::mutant("guild-gate-unprefixed-empty")))
        return ungated("The object's body does not open with \"guild\":\"" + std::string(guild) + "\".", key);
    if (!reaches_no_blob && !perf::mutant("guild-gate-any-body") && hex_of(detail::sha256_of(*channel_body)) != proof.body_sha256())
        return ungated("The closure proof was made for a different manifest body.", key);
    return put_manifest_object(key, signed_object, condition);
}

Result<PutOutcome> RemoteStore::put_manifest_object(std::string_view key, std::span<const u8> signed_object, const PutCondition& condition) {
    const auto md5 = md5_of(signed_object);
    if (!md5) return detail::fail<PutOutcome>("PUBLISH.REMOTE_BODY", "Windows could not hash the manifest (MD5).", std::string(key));
    Body body;
    body.bytes = signed_object;
    body.sha256_hex = hex_of(detail::sha256_of(signed_object));
    body.md5 = *md5;
    return do_put(key, body, "application/octet-stream", "no-cache", condition, Transfer{});
}

}  // namespace echo::publish
