#pragma once
// Testing a map as nevr's CDN loader sees it, without publishing (CDN E6). The editor signs its .nevrmap with a
// per-machine dev key and writes it to <nevr root>\maps\local, the folder nevr reads LOCAL maps from:
//   <file>.nevrmap           the package, unchanged
//   <file>.nevrmap.minisig   minisign "ED" (Ed25519 over BLAKE2b-512 of the file), trusted comment "nevr-local <id>"
//   dev_key.pub              the dev key's minisign public key; nevr trusts it for this folder only, never for a channel
// The secret key lives in the editor's settings folder. It is never committed, printed or logged, and no diagnostic
// quotes it.

#include <array>
#include <cstdint>
#include <filesystem>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <echo/foundation/primitives.hpp>

namespace echo::nevr {

inline constexpr std::wstring_view kLocalMapsUnderNevrRoot = L"maps\\local";
inline constexpr std::string_view  kLocalDevKeyPubName = "dev_key.pub";
inline constexpr std::string_view  kMinisigExtension = ".minisig";
inline constexpr std::string_view  kLocalTrustedCommentPrefix = "nevr-local ";

std::filesystem::path local_maps_folder(const std::filesystem::path& nevr_root);

class DevKey {
public:
    // Reads `key_file`, or makes a new key there when it does not exist yet. A file that is there but unreadable
    // or malformed is refused (LOCALMAP.KEY), never replaced: a key nevr already trusts would stop working.
    static Result<DevKey> load_or_create(const std::filesystem::path& key_file);

    DevKey(const DevKey&) = delete;
    DevKey& operator=(const DevKey&) = delete;
    DevKey(DevKey&&) noexcept;
    DevKey& operator=(DevKey&&) noexcept;
    ~DevKey();   // wipes the secret

    const std::array<std::uint8_t, 8>&  key_id() const noexcept { return key_id_; }
    const std::array<std::uint8_t, 32>& public_key() const noexcept { return public_key_; }
    // The minisign public key file: an untrusted comment line, then base64("Ed" + key id + public key).
    std::string public_key_file() const;
    // A minisign "ED" signature of `file` in its four-line text form.
    std::string sign(std::span<const std::uint8_t> file, std::string_view trusted_comment) const;

private:
    DevKey() = default;
    std::array<std::uint8_t, 8>  key_id_{};
    std::array<std::uint8_t, 32> public_key_{};
    std::array<std::uint8_t, 64> secret_{};
};

struct WrittenFile {
    std::filesystem::path        path;
    std::array<std::uint8_t, 32> sha256{};
    bool operator==(const WrittenFile&) const = default;
};

// Copies `nevrmap` into local_maps_folder(nevr_root) under its own file name, then its signature, and writes
// dev_key.pub when it is missing or names another key. The package and the signature are journaled in
// `journal` before they are written, so a run that never cleans up (the editor closed mid-test, a crash) is
// swept next time. Returns the package and the signature; dev_key.pub is kept between tests and not returned.
// Refused: a missing nevr root (LOCALMAP.NO_NEVR), and a file of that name already there that this editor did
// not write (LOCALMAP.NOT_OURS), which is never overwritten.
Result<std::vector<WrittenFile>> stage_local_map(const std::filesystem::path& nevrmap, const std::filesystem::path& nevr_root,
                                                 const DevKey&, std::string_view map_id, const std::filesystem::path& journal);

struct LocalCleanup {
    std::vector<std::filesystem::path> removed;
    std::vector<std::filesystem::path> in_use;    // still open (the game holds it); kept in the journal for the next sweep
    std::vector<std::filesystem::path> changed;   // no longer the bytes we wrote: left alone and forgotten
};

// Deletes each file only while its bytes still hash to what was written, and keeps the journal to what is left.
LocalCleanup remove_local_files(std::span<const WrittenFile>, const std::filesystem::path& journal);
// remove_local_files over everything `journal` lists.
LocalCleanup sweep_local_journal(const std::filesystem::path& journal);

// "<sha256 hex>\t<utf-8 path>" lines; a missing file is an empty journal, a malformed line is skipped.
std::vector<WrittenFile> read_local_journal(const std::filesystem::path& journal);

namespace detail {
// Must-fail switches for local_maps_tests only.
enum class LocalMapsMutant : std::uint8_t { None, IgnoreOwnership, LegacySignature };
void set_local_maps_mutant(LocalMapsMutant) noexcept;
}  // namespace detail

}  // namespace echo::nevr
