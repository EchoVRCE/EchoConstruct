#pragma once
// Shared by the evr sources and their tests.

#include <echo/evr/evr_runtime.hpp>
#include <echo/foundation/primitives.hpp>

#include <map>

namespace echo::evr::detail {

namespace fs = std::filesystem;

inline constexpr std::wstring_view kLoaderDll = L"hid.dll";
inline constexpr std::wstring_view kGameExe = L"echovr.exe";
inline constexpr std::wstring_view kManifestFile = L"manifest.signed.json";
inline constexpr std::string_view  kMapLoaderFile = "EvrMapLoader.dll";
inline constexpr std::string_view  kFeedUrl =
    "https://github.com/echo-vrce/EVR-Runtime/releases/latest/download/manifest.signed.json";
inline constexpr std::string_view kNoNetworkVariable = "ECHO_EVR_NO_NETWORK";   // set by the tests

inline constexpr std::uint64_t kMaxManifestBytes = 1ull << 20;
inline constexpr std::uint64_t kMaxFileBytes = 256ull << 20;
inline constexpr std::uint64_t kMaxReleaseBytes = 1ull << 30;
inline constexpr std::size_t   kMaxFiles = 512;
inline constexpr std::uint64_t kSpaceMargin = 64ull << 20;

inline Problem problem(Reason reason, std::string subject = {}, std::string detail = {}) {
    return {reason, std::move(subject), std::move(detail)};
}
inline Problem problem(Reason reason, const char* subject, std::string detail = {}) {
    return {reason, subject, std::move(detail)};
}
inline Problem problem(Reason reason, const fs::path& subject, std::string detail = {}) {
    return {reason, path_utf8(subject), std::move(detail)};
}

Seams with_defaults(Seams);

// ── files.cpp ──
std::string                sha256_bytes(std::string_view);
std::string                sha256_file(const fs::path&);                          // empty when it cannot be read
std::optional<std::string> read_file(const fs::path&, std::uint64_t max_bytes);   // nullopt: missing, unreadable or larger
bool                       file_exists(const fs::path&);
bool                       is_link(const fs::path&);                              // a junction or symbolic link
bool                       dir_writable(const fs::path&);
std::string                product_name(const fs::path&);                         // VERSIONINFO
// Both go through <name>.echoconstruct.tmp and a rename, so the target is never half written.
Problem write_file(const fs::path& target, std::string_view bytes);
Problem copy_checked(const fs::path& from, const fs::path& to, std::string_view sha256);   // sha256 empty: not checked
bool    delete_file(const fs::path&);
fs::path temporary_name(const fs::path& target);
bool    make_junction(const fs::path& link, const fs::path& target);
bool    delete_link(const fs::path&);                                             // the link, never its target
bool    delete_tree(const fs::path& dir, const fs::path& keep_file = {});         // removes links as links

std::optional<std::vector<std::uint8_t>>    base64_decode(std::string_view);
std::optional<std::array<std::uint32_t, 3>> parse_version(std::string_view);     // "1.0.1", nothing else
std::string                                 lowered(std::string);
bool contains_name(std::string_view bytes, std::string_view name);   // NUL-terminated, as in an export table

// ── http.cpp, release.cpp ──
HttpReply wininet_get(std::string_view url, std::uint64_t max_bytes, Progress&);
bool      is_allowed_address(std::string_view url);    // https on their releases or GitHub's own release storage
bool      is_release_file_url(std::string_view url);   // https on their releases
bool      is_safe_path(std::string_view path);         // relative, plain characters, no device names
fs::path  download_dir(const fs::path& work_dir, std::string_view version);   // hid.dll and files\...
// Signature and format, not whether the release is still offered.
ReleaseCheck verify_envelope(std::string_view envelope, const Seams&);
// `with_loader` false when hid.dll is already in place.
Problem download_release(const Release& verified, bool with_loader, const Seams&, Progress&);
// Signature, and the size and hash of every file, whatever the folder is called.
ReleaseCheck verify_files(const fs::path& dir, const Seams&);
// A checked release with its hid.dll in our own download folder, for a test copy. One that is still offered is used
// without asking GitHub; an expired one is replaced by the newest, or used when that can't be had.
ReleaseCheck own_release(const Seams&, Progress&);

// ── licences.cpp ──
struct LicenceFile { std::string name, text; };
// EVR-Runtime's LICENSE and NOTICE, without those the release itself holds. They go beside the release's files.
std::vector<LicenceFile> licences_missing_from(const Release&);

// ── detect.cpp ──
fs::path plugins_dir(const fs::path& bin);
fs::path version_dir(const fs::path& bin, std::string_view version);
enum class HidDll { None, EvrRuntime, Other };
HidDll hid_dll_owner(const fs::path& bin);
bool   has_nevr(const fs::path& bin);

// plugins\state.json, the runtime's own record.
struct LoaderState {
    std::string installed, pending;
    unsigned    boot_fails = 0;
    std::vector<std::string> bad;
};
std::optional<LoaderState> parse_state(std::string_view json);
std::string new_state(std::string_view version);
// `installed` chosen, nothing pending, no failed starts; everything else is kept. Empty when `json` is not an object.
std::string choose_version(std::string_view json, std::string_view version);

}  // namespace echo::evr::detail
