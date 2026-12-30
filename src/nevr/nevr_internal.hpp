#pragma once
// Shared by the trust sources and the trust tests; not part of the frozen interface.

#include <array>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <echo/nevr/nevr_trust.hpp>

namespace echo::nevr {

// The manifest_version current when this build was made (verifying-a-release.md "compile in a minimum"):
// a fresh install or a lost state file is never rolled back below it.
inline constexpr std::uint64_t kMinManifestVersion = 36;

inline constexpr std::uint64_t kManifestMaxBytes = 1u << 20;
inline constexpr std::uint64_t kSignatureMaxBytes = 1024;
inline constexpr std::string_view kGitHubLatestApi = "https://api.github.com/repos/EchoTools/nevr-runtime/releases/latest";
inline constexpr std::string_view kGitHubDownloadPrefix = "https://github.com/EchoTools/nevr-runtime/releases/download/";

// Set in the environment by the trust tests: the WinInet fetch then refuses every request.
inline constexpr std::string_view kNoNetworkEnvVar = "ECHO_NEVR_NO_NETWORK";

Diagnostic blocking(std::string code, std::string message, std::string subject = {});
template <class T>
Result<T> fail(std::string code, std::string message, std::string subject = {}) {
    return Result<T>(std::vector<Diagnostic>{blocking(std::move(code), std::move(message), std::move(subject))});
}
Status fail_status(std::string code, std::string message, std::string subject = {});
std::string first_message(std::span<const Diagnostic>);

using Sha256 = std::array<std::uint8_t, 32>;
Sha256 sha256_of(std::span<const std::uint8_t>);
std::string hex_lower(std::span<const std::uint8_t>);
bool is_sha256_hex(std::string_view);
std::optional<std::vector<std::uint8_t>> base64_decode(std::string_view);

// "X.Y.Z" with no leading zeros; nullopt for anything else.
std::optional<std::array<std::uint32_t, 3>> parse_version(std::string_view);
// "YYYY-MM-DDTHH:MM:SSZ" naming a real UTC time. Two such strings compare as their times do.
bool is_utc_timestamp(std::string_view);
std::string utc_timestamp(std::chrono::system_clock::time_point);

// The artifact path rule of verifying-a-release.md step 8: v<ver>/nevr-runtime-v<ver>-<name>, name in [a-z0-9.-].
bool artifact_path_is_valid(std::string_view path, std::string_view version, std::string_view kind);

struct GitHubAsset { std::string digest, browser_download_url; };
std::optional<GitHubAsset> find_github_asset(std::span<const std::uint8_t> releases_json, std::string_view tag,
                                             std::string_view asset_name);

// The production defaults behind an empty seam.
Result<HttpResponse> wininet_fetch(std::string_view url, std::uint64_t max_bytes, bool follow_redirects,
                                   std::string_view if_none_match);
Result<std::string> verify_authenticode(const std::filesystem::path&);
Result<HttpResponse> seam_fetch(const TrustSeams&, std::string_view url, std::uint64_t max_bytes, bool follow_redirects,
                                std::string_view if_none_match = {});

// While alive, wininet_fetch on this thread reports bytes into `progress` and stops when it is cancelled.
class ScopedFetchProgress {
public:
    explicit ScopedFetchProgress(FetchProgress&);
    ~ScopedFetchProgress();
    ScopedFetchProgress(const ScopedFetchProgress&) = delete;
    ScopedFetchProgress& operator=(const ScopedFetchProgress&) = delete;
private:
    FetchProgress* previous_;
};

// Steps 1-5 of the order of checks (signature, schema/product, version, expiry, revoked_keys shape); the
// channel and artifact checks come after the state is stored.
Result<VerifiedManifest> verify_manifest_before_store(std::span<const std::uint8_t> bytes, std::string_view sig_text,
                                                      std::span<const PinnedKey> pins, const ManifestState& stored,
                                                      std::chrono::system_clock::time_point now);
Status check_channel_and_artifact(const VerifiedManifest&);

struct StoredState {
    ManifestState state;
    std::string last_manifest_sha256;   // empty on a first run
};
// A missing directory or state.json is a first run; any other read problem is an error, never an empty state.
Result<StoredState> read_stored_state(const std::filesystem::path& state_dir);
// The stored manifest bytes, only when they hash to last_manifest_sha256.
std::optional<std::vector<std::uint8_t>> read_stored_manifest(const std::filesystem::path& state_dir, const StoredState&);

}  // namespace echo::nevr
