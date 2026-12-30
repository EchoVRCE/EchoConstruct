#include <echo/nevr/local_maps.hpp>

#include "nevr_internal.hpp"

#include <echo/distribution/nevrmap_format.hpp>

#include <windows.h>
#include <bcrypt.h>

#include <algorithm>
#include <map>
#include <system_error>
#include <utility>

#include <monocypher-ed25519.h>
#include <monocypher.h>

namespace echo::nevr {
namespace fs = std::filesystem;
namespace {

constexpr std::string_view kKeyFileHeader = "EchoConstruct local test key v1";
constexpr std::size_t      kKeyFileBytes = 8 + 32;   // key id, then the Ed25519 seed

detail::LocalMapsMutant g_mutant = detail::LocalMapsMutant::None;

std::string base64_encode(std::span<const std::uint8_t> bytes) {
    static constexpr char kAlphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve((bytes.size() + 2) / 3 * 4);
    for (std::size_t i = 0; i < bytes.size(); i += 3) {
        const std::size_t   n = (std::min)(std::size_t{3}, bytes.size() - i);
        const std::uint32_t v = (std::uint32_t{bytes[i]} << 16) | (n > 1 ? std::uint32_t{bytes[i + 1]} << 8 : 0u) | (n > 2 ? bytes[i + 2] : 0u);
        out += kAlphabet[(v >> 18) & 63];
        out += kAlphabet[(v >> 12) & 63];
        out += n > 1 ? kAlphabet[(v >> 6) & 63] : '=';
        out += n > 2 ? kAlphabet[v & 63] : '=';
    }
    return out;
}

std::optional<Sha256> parse_sha256_hex(std::string_view hex) {
    if (!is_sha256_hex(hex)) return std::nullopt;
    const auto nibble = [](char c) { return c <= '9' ? c - '0' : (c | 0x20) - 'a' + 10; };
    Sha256 out{};
    for (std::size_t i = 0; i < out.size(); ++i) out[i] = static_cast<std::uint8_t>(nibble(hex[2 * i]) << 4 | nibble(hex[2 * i + 1]));
    return out;
}

std::span<const std::uint8_t> as_bytes(std::string_view text) { return {reinterpret_cast<const std::uint8_t*>(text.data()), text.size()}; }

// Written beside the target and renamed over it, so a reader never sees half a file.
Status write_replacing(const fs::path& target, std::span<const std::uint8_t> bytes) {
    std::error_code ec;
    fs::create_directories(target.parent_path(), ec);
    const fs::path partial = fs::path(target).concat(L".partial");
    if (Status wrote = fs_bytes::write_all_bytes(partial, bytes); !wrote.ok()) return wrote;
    fs::rename(partial, target, ec);
    if (ec) {
        fs::remove(partial, ec);
        return fail_status("LOCALMAP.WRITE", "Windows did not let the editor write " + path_utf8(target) + ". Close any program using it, then test again.",
                           path_utf8(target));
    }
    return {};
}

Status write_journal(const fs::path& journal, std::span<const WrittenFile> entries) {
    std::error_code ec;
    if (entries.empty()) {
        fs::remove(journal, ec);
        return {};
    }
    std::string text;
    for (const WrittenFile& e : entries) text += hex_lower(e.sha256) + "\t" + path_utf8(e.path) + "\n";
    return write_replacing(journal, as_bytes(text));
}

std::optional<Sha256> file_sha256(const fs::path& file) {
    Result<std::vector<std::uint8_t>> bytes = fs_bytes::read_all_bytes(file);
    if (!bytes.has_value()) return std::nullopt;
    return sha256_of(bytes.value());
}

bool valid_map_id(std::string_view id) {
    return !id.empty() && id.size() <= 63 && std::all_of(id.begin(), id.end(), [](char c) {
               return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
           });
}

}  // namespace

void detail::set_local_maps_mutant(LocalMapsMutant mutant) noexcept { g_mutant = mutant; }

fs::path local_maps_folder(const fs::path& nevr_root) { return nevr_root / kLocalMapsUnderNevrRoot; }

DevKey::DevKey(DevKey&& other) noexcept : key_id_(other.key_id_), public_key_(other.public_key_), secret_(other.secret_) {
    crypto_wipe(other.secret_.data(), other.secret_.size());
}

DevKey& DevKey::operator=(DevKey&& other) noexcept {
    if (this != &other) {
        key_id_ = other.key_id_;
        public_key_ = other.public_key_;
        secret_ = other.secret_;
        crypto_wipe(other.secret_.data(), other.secret_.size());
    }
    return *this;
}

DevKey::~DevKey() { crypto_wipe(secret_.data(), secret_.size()); }

Result<DevKey> DevKey::load_or_create(const fs::path& key_file) {
    const auto damaged = [&key_file] {
        return fail<DevKey>("LOCALMAP.KEY",
                            "The editor's local test key (" + path_utf8(key_file) + ") cannot be read. Delete that file and test again: the "
                            "editor makes a new key.",
                            path_utf8(key_file));
    };
    std::array<std::uint8_t, kKeyFileBytes> raw{};
    std::error_code ec;
    if (!fs::exists(key_file, ec)) {
        if (BCryptGenRandom(nullptr, raw.data(), static_cast<ULONG>(raw.size()), BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0) {
            return fail<DevKey>("LOCALMAP.KEY", "Windows did not give the editor random bytes for a local test key.");
        }
        std::string text = std::string(kKeyFileHeader) + "\n" + base64_encode(raw) + "\n";
        fs::create_directories(key_file.parent_path(), ec);
        const fs::path partial = fs::path(key_file).concat(L".partial");
        const Status   wrote = fs_bytes::write_all_bytes(partial, as_bytes(text));
        crypto_wipe(text.data(), text.size());
        crypto_wipe(raw.data(), raw.size());
        if (!wrote.ok()) {
            fs::remove(partial, ec);
            return fail<DevKey>("LOCALMAP.KEY", "The editor could not save its local test key in " + path_utf8(key_file.parent_path()) + ".");
        }
        // Never over a key another editor window saved first: that one is the key nevr may already trust.
        const bool placed = MoveFileExW(partial.c_str(), key_file.c_str(), MOVEFILE_WRITE_THROUGH) != 0;
        fs::remove(partial, ec);
        if (!placed && !fs::exists(key_file, ec)) {
            return fail<DevKey>("LOCALMAP.KEY", "The editor could not save its local test key in " + path_utf8(key_file.parent_path()) + ".");
        }
    }
    Result<std::vector<std::uint8_t>> bytes = fs_bytes::read_all_bytes(key_file);
    if (!bytes.has_value()) return damaged();
    std::string_view text(reinterpret_cast<const char*>(bytes.value().data()), bytes.value().size());
    const std::size_t newline = text.find('\n');
    std::optional<std::vector<std::uint8_t>> decoded;
    if (newline != std::string_view::npos && text.substr(0, newline) == kKeyFileHeader) {
        std::string_view line = text.substr(newline + 1);
        while (!line.empty() && (line.back() == '\n' || line.back() == '\r')) line.remove_suffix(1);
        decoded = base64_decode(line);
    }
    crypto_wipe(bytes.value().data(), bytes.value().size());
    if (!decoded || decoded->size() != kKeyFileBytes) {
        if (decoded) crypto_wipe(decoded->data(), decoded->size());
        return damaged();
    }
    DevKey key;
    std::copy_n(decoded->begin(), key.key_id_.size(), key.key_id_.begin());
    std::array<std::uint8_t, 32> seed{};
    std::copy_n(decoded->begin() + 8, seed.size(), seed.begin());
    crypto_wipe(decoded->data(), decoded->size());
    crypto_ed25519_key_pair(key.secret_.data(), key.public_key_.data(), seed.data());   // wipes the seed
    return key;
}

std::string DevKey::public_key_file() const {
    std::vector<std::uint8_t> blob{'E', 'd'};
    blob.insert(blob.end(), key_id_.begin(), key_id_.end());
    blob.insert(blob.end(), public_key_.begin(), public_key_.end());
    return "untrusted comment: EchoConstruct local test key\n" + base64_encode(blob) + "\n";
}

std::string DevKey::sign(std::span<const std::uint8_t> file, std::string_view trusted_comment) const {
    std::uint8_t digest[64];
    crypto_blake2b(digest, sizeof digest, file.data(), file.size());
    std::array<std::uint8_t, 64> signature{};
    crypto_ed25519_sign(signature.data(), secret_.data(), digest, sizeof digest);

    std::vector<std::uint8_t> blob{'E', static_cast<std::uint8_t>(g_mutant == detail::LocalMapsMutant::LegacySignature ? 'd' : 'D')};
    blob.insert(blob.end(), key_id_.begin(), key_id_.end());
    blob.insert(blob.end(), signature.begin(), signature.end());

    std::vector<std::uint8_t> signed_comment(signature.begin(), signature.end());
    signed_comment.insert(signed_comment.end(), trusted_comment.begin(), trusted_comment.end());
    std::array<std::uint8_t, 64> global{};
    crypto_ed25519_sign(global.data(), secret_.data(), signed_comment.data(), signed_comment.size());

    return "untrusted comment: signature from EchoConstruct local test key\n" + base64_encode(blob) + "\ntrusted comment: " +
           std::string(trusted_comment) + "\n" + base64_encode(global) + "\n";
}

std::vector<WrittenFile> read_local_journal(const fs::path& journal) {
    std::vector<WrittenFile> out;
    Result<std::vector<std::uint8_t>> bytes = fs_bytes::read_all_bytes(journal);
    if (!bytes.has_value()) return out;
    const std::string text(bytes.value().begin(), bytes.value().end());
    std::string_view rest(text);
    while (!rest.empty()) {
        const std::size_t end = rest.find('\n');
        std::string_view  line = rest.substr(0, end);
        rest.remove_prefix(end == std::string_view::npos ? rest.size() : end + 1);
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        const std::size_t tab = line.find('\t');
        if (tab == std::string_view::npos || tab + 1 >= line.size()) continue;
        const std::optional<Sha256> sha = parse_sha256_hex(line.substr(0, tab));
        if (!sha) continue;
        out.push_back({path_from_utf8(line.substr(tab + 1)), *sha});
    }
    return out;
}

Result<std::vector<WrittenFile>> stage_local_map(const fs::path& nevrmap, const fs::path& nevr_root, const DevKey& key,
                                                 std::string_view map_id, const fs::path& journal) {
    using Out = std::vector<WrittenFile>;
    std::error_code ec;
    if (nevr_root.empty() || !fs::is_directory(nevr_root, ec)) {
        return fail<Out>("LOCALMAP.NO_NEVR",
                         "nEVR is not installed for this Windows user" + (nevr_root.empty() ? std::string() : " (" + path_utf8(nevr_root) + " is missing)") +
                             ", so there is nowhere to test an online map. Install it from Settings > Game, then test again.");
    }
    if (!valid_map_id(map_id)) return fail<Out>("LOCALMAP.ID", "'" + std::string(map_id) + "' can't be the id of an online map: use letters, digits and _.");
    Result<std::vector<std::uint8_t>> package = fs_bytes::read_all_bytes(nevrmap);
    if (!package.has_value()) return Result<Out>(std::vector<Diagnostic>(package.diagnostics().begin(), package.diagnostics().end()));

    const fs::path    folder = local_maps_folder(nevr_root);
    const fs::path    target = folder / path_from_utf8(nevrmap::nevrmap_file_name(map_id, nevrmap::kPlatformPc));
    const fs::path    signature_file = fs::path(target) += path_from_utf8(kMinisigExtension);
    const std::string signature = key.sign(package.value(), std::string(kLocalTrustedCommentPrefix) + std::string(map_id));
    const Out         written{{target, sha256_of(package.value())}, {signature_file, sha256_of(as_bytes(signature))}};

    std::vector<WrittenFile> journaled = read_local_journal(journal);
    for (const WrittenFile& file : written) {
        if (!fs::exists(file.path, ec)) continue;
        const std::optional<Sha256> now = file_sha256(file.path);
        const bool ours = now && std::any_of(journaled.begin(), journaled.end(), [&](const WrittenFile& j) { return j.path == file.path && j.sha256 == *now; });
        if (!ours && g_mutant != detail::LocalMapsMutant::IgnoreOwnership) {
            return fail<Out>("LOCALMAP.NOT_OURS",
                             path_utf8(file.path) + " is already there and the editor did not write it, so it was left alone. Move it out of "
                             "that folder, then test again.",
                             path_utf8(file.path));
        }
    }
    // Journaled first: whatever happens next, the next sweep knows these names are ours.
    journaled.insert(journaled.end(), written.begin(), written.end());
    if (Status noted = write_journal(journal, journaled); !noted.ok()) return Result<Out>(std::vector<Diagnostic>(noted.diagnostics().begin(), noted.diagnostics().end()));

    // The package before its signature: nevr mounts nothing from a package without one.
    if (Status wrote = write_replacing(target, package.value()); !wrote.ok()) return Result<Out>(std::vector<Diagnostic>(wrote.diagnostics().begin(), wrote.diagnostics().end()));
    if (Status wrote = write_replacing(signature_file, as_bytes(signature)); !wrote.ok()) {
        return Result<Out>(std::vector<Diagnostic>(wrote.diagnostics().begin(), wrote.diagnostics().end()));
    }
    const fs::path    pub_file = folder / path_from_utf8(kLocalDevKeyPubName);
    const std::string pub = key.public_key_file();
    Result<std::vector<std::uint8_t>> current_pub = fs_bytes::read_all_bytes(pub_file);
    if (!current_pub.has_value() || !std::equal(current_pub.value().begin(), current_pub.value().end(), pub.begin(), pub.end())) {
        if (Status wrote = write_replacing(pub_file, as_bytes(pub)); !wrote.ok()) return Result<Out>(std::vector<Diagnostic>(wrote.diagnostics().begin(), wrote.diagnostics().end()));
    }

    // Older entries for these names no longer match what is on disk.
    std::erase_if(journaled, [&](const WrittenFile& j) {
        return std::any_of(written.begin(), written.end(), [&](const WrittenFile& w) { return w.path == j.path && w.sha256 != j.sha256; });
    });
    write_journal(journal, journaled);
    return written;
}

LocalCleanup remove_local_files(std::span<const WrittenFile> files, const fs::path& journal) {
    std::map<fs::path, std::vector<Sha256>> wanted;
    for (const WrittenFile& f : files) wanted[f.path].push_back(f.sha256);

    LocalCleanup out;
    std::vector<WrittenFile> kept;
    for (const auto& [path, shas] : wanted) {
        std::error_code ec;
        if (!fs::exists(path, ec)) continue;
        const std::optional<Sha256> now = file_sha256(path);
        if (!now) {
            out.in_use.push_back(path);
            for (const Sha256& sha : shas) kept.push_back({path, sha});
            continue;
        }
        if (std::find(shas.begin(), shas.end(), *now) == shas.end() && g_mutant != detail::LocalMapsMutant::IgnoreOwnership) {
            out.changed.push_back(path);
            continue;
        }
        if (fs::remove(path, ec); ec) {
            out.in_use.push_back(path);
            kept.push_back({path, *now});
        } else {
            out.removed.push_back(path);
        }
    }

    std::vector<WrittenFile> journaled = read_local_journal(journal);
    std::erase_if(journaled, [&](const WrittenFile& j) { return wanted.contains(j.path); });
    journaled.insert(journaled.end(), kept.begin(), kept.end());
    write_journal(journal, journaled);
    return out;
}

LocalCleanup sweep_local_journal(const fs::path& journal) {
    const std::vector<WrittenFile> listed = read_local_journal(journal);
    return remove_local_files(listed, journal);
}

}  // namespace echo::nevr
