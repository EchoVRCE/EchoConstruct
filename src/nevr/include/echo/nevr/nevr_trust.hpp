#pragma once
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>
#include <echo/foundation/primitives.hpp>   // echo::Status, echo::Result<T> (as fs_bytes uses them)

namespace echo::nevr {

inline constexpr std::string_view kManifestUrl = "https://evr.echo.taxi/nevr-runtime/manifest.json";
inline constexpr std::string_view kReleaseBaseUrl = "https://evr.echo.taxi/nevr-runtime/";
inline constexpr std::string_view kGitHubReleasesApi = "https://api.github.com/repos/EchoTools/nevr-runtime/releases?per_page=20";
inline constexpr std::string_view kReleasesPage = "https://github.com/EchoTools/nevr-runtime/releases";

struct PinnedKey { std::string label; std::array<std::uint8_t, 8> key_id; std::array<std::uint8_t, 32> public_key; };
std::span<const PinnedKey> release_pins();                              // K1, K2, KR
Result<PinnedKey> parse_minisign_public_key(std::string_view label, std::string_view base64_line);

enum class SigCheck { Ok, Malformed, UnknownKey, RevokedKey, WrongAlgorithm, BadSignature, BadTrustedComment };
SigCheck verify_minisign(std::span<const std::uint8_t> file, std::string_view sig_text, std::span<const PinnedKey> pins,
                         std::span<const std::string> revoked_key_ids_hex, std::string* trusted_comment = nullptr);

struct Member { std::string path, sha256; std::uint64_t size = 0; };
struct Artifact { std::string name, kind, platform, path, sha256; std::uint64_t size = 0; std::vector<Member> contents;
                  std::string raw_json; };
struct Release { std::string version, tag, github_release, notes; std::vector<Artifact> artifacts;
                 const Artifact* find(std::string_view kind) const; };
struct ManifestState { std::uint64_t highest_version = 0; std::vector<std::string> revoked_key_ids_hex; };
struct VerifiedManifest { std::uint64_t manifest_version = 0; std::string expires;
                          std::map<std::string, std::string> channels;   // "stable" -> "6.16.5"
                          std::map<std::string, Release> releases; std::vector<std::string> revoked_key_ids_hex;
                          std::vector<std::uint8_t> bytes; };

Result<VerifiedManifest> verify_manifest(std::span<const std::uint8_t> bytes, std::string_view sig_text,
                                         std::span<const PinnedKey> pins, const ManifestState& stored,
                                         std::chrono::system_clock::time_point now);
ManifestState load_manifest_state(const std::filesystem::path& state_dir);
Status        store_manifest_state(const std::filesystem::path& state_dir, const VerifiedManifest&);   // step 6, last

struct HttpResponse { int status = 0; std::vector<std::uint8_t> body; std::string etag; };
struct TrustSeams {
    std::function<Result<HttpResponse>(std::string_view url, std::uint64_t max_bytes, bool follow_redirects,
                                       std::string_view if_none_match)> fetch;               // default: WinInet
    std::function<Result<std::string>(const std::filesystem::path&)> authenticode;            // signer subject; default WinVerifyTrust
    std::span<const PinnedKey> pins = release_pins();
    std::string base_url = std::string(kReleaseBaseUrl);
};

struct LatestCheck {
    enum class State { Verified, Offline, Unverified } state = State::Offline;
    std::optional<VerifiedManifest> manifest;
    std::string stable;                      // channels.stable when Verified
    std::string github_latest_tag;           // GitHub's "Latest" flag, display only
    std::optional<bool> github_digest_agrees;   // nullopt = GitHub unreachable
    std::vector<std::string> notes;          // plain sentences for the UI and CLI
};
LatestCheck check_latest(const TrustSeams&, const std::filesystem::path& state_dir, std::chrono::system_clock::time_point now,
                         bool force);       // force = "Check now" (skips the 24 h rule)

enum class Compat { Compatible, NewerApiHeldBack, UnknownHeldBack, TooOld };
struct CompatVerdict { Compat verdict = Compat::UnknownHeldBack; std::optional<unsigned> target_api; std::string why; };
std::optional<unsigned> parse_plugin_api_version(std::string_view header_text);
CompatVerdict judge_compat(std::optional<unsigned> target_api, unsigned built, unsigned min);
std::string   plugin_header_url(std::string_view tag);
CompatVerdict check_compat(const TrustSeams&, std::string_view tag);   // fetch + parse + judge

struct FetchProgress { std::atomic<unsigned long long> done{}, total{}; std::atomic<bool> cancel{}; };
struct VerifiedPackage { std::string version; std::filesystem::path dir, installer_exe; std::string zip_sha256;
                         std::vector<std::string> signers; };
Result<VerifiedPackage> fetch_and_verify_package(const VerifiedManifest&, std::string_view version, std::string_view kind,
                                                 const std::filesystem::path& packages_dir, const TrustSeams&, FetchProgress&);
Result<VerifiedPackage> verify_package_zip(const std::filesystem::path& zip, const Artifact&, std::string_view version,
                                           const std::filesystem::path& packages_dir, const TrustSeams&);

}  // namespace echo::nevr
