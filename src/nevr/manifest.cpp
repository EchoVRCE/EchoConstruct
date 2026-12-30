#include "nevr_internal.hpp"

#include <algorithm>
#include <cstdlib>
#include <memory>

#include <echo/foundation/primitives.hpp>
#include <yyjson.h>

namespace echo::nevr {

namespace fs = std::filesystem;

namespace {

struct DocFree { void operator()(yyjson_doc* d) const { yyjson_doc_free(d); } };
using Doc = std::unique_ptr<yyjson_doc, DocFree>;

Doc parse_json(std::span<const std::uint8_t> bytes) {
    return Doc(yyjson_read(reinterpret_cast<const char*>(bytes.data()), bytes.size(), 0));
}

std::optional<std::string> str_of(yyjson_val* obj, const char* key) {
    yyjson_val* v = yyjson_obj_get(obj, key);
    if (!yyjson_is_str(v)) return std::nullopt;
    return std::string(yyjson_get_str(v), yyjson_get_len(v));
}

std::optional<std::uint64_t> uint_of(yyjson_val* obj, const char* key) {
    yyjson_val* v = yyjson_obj_get(obj, key);
    if (yyjson_is_uint(v)) return yyjson_get_uint(v);
    if (yyjson_is_sint(v) && yyjson_get_sint(v) >= 0) return static_cast<std::uint64_t>(yyjson_get_sint(v));
    return std::nullopt;
}

template <class T>
Result<T> manifest_fail(std::string code, std::string message) {
    return fail<T>("NEVR.MANIFEST." + code, "nevr's release manifest is refused: " + message, "manifest.json");
}

Result<Artifact> parse_artifact(yyjson_val* a) {
    if (!yyjson_is_obj(a)) return manifest_fail<Artifact>("ARTIFACT", "an artifact is not an object");
    Artifact out;
    out.name = str_of(a, "name").value_or("");
    out.kind = str_of(a, "kind").value_or("");
    out.platform = str_of(a, "platform").value_or("");
    out.path = str_of(a, "path").value_or("");
    out.sha256 = str_of(a, "sha256").value_or("");
    out.size = uint_of(a, "size").value_or(0);
    if (yyjson_val* contents = yyjson_obj_get(a, "contents")) {
        if (!yyjson_is_arr(contents)) return manifest_fail<Artifact>("ARTIFACT", out.name + " has contents that are not a list");
        std::size_t idx, max;
        yyjson_val* c;
        yyjson_arr_foreach(contents, idx, max, c) {
            const auto path = str_of(c, "path");
            const auto sha = str_of(c, "sha256");
            const auto size = uint_of(c, "size");
            if (!path || path->empty() || !sha || !is_sha256_hex(*sha) || !size) {
                return manifest_fail<Artifact>("ARTIFACT", out.name + " lists a member without a path, sha256 or size");
            }
            out.contents.push_back(Member{*path, *sha, *size});
        }
    }
    std::size_t length = 0;
    if (char* text = yyjson_val_write(a, 0, &length)) {
        out.raw_json.assign(text, length);
        std::free(text);
    }
    return out;
}

Result<Release> parse_release(std::string_view key, yyjson_val* r) {
    if (!yyjson_is_obj(r)) return manifest_fail<Release>("RELEASE", "release " + std::string(key) + " is not an object");
    Release out;
    out.version = str_of(r, "version").value_or("");
    out.tag = str_of(r, "tag").value_or("");
    out.github_release = str_of(r, "github_release").value_or("");
    out.notes = str_of(r, "notes").value_or("");
    yyjson_val* artifacts = yyjson_obj_get(r, "artifacts");
    if (!yyjson_is_arr(artifacts)) return manifest_fail<Release>("RELEASE", "release " + std::string(key) + " has no artifact list");
    std::size_t idx, max;
    yyjson_val* a;
    yyjson_arr_foreach(artifacts, idx, max, a) {
        auto artifact = parse_artifact(a);
        if (!artifact.ok()) return Result<Release>(std::vector<Diagnostic>(artifact.diagnostics().begin(), artifact.diagnostics().end()));
        out.artifacts.push_back(std::move(artifact.value()));
    }
    return out;
}

// Steps 3-5 and the revoked_keys shape, on bytes whose signature has already been checked.
Result<VerifiedManifest> parse_manifest_body(std::span<const std::uint8_t> bytes, const ManifestState& stored,
                                             std::chrono::system_clock::time_point now) {
    const Doc doc = parse_json(bytes);
    yyjson_val* root = doc ? yyjson_doc_get_root(doc.get()) : nullptr;
    if (!yyjson_is_obj(root)) return manifest_fail<VerifiedManifest>("JSON", "it is not a JSON object");
    if (uint_of(root, "schema_version") != 1u || str_of(root, "product") != "nevr-runtime") {
        return manifest_fail<VerifiedManifest>("SCHEMA", "schema_version is not 1 or product is not nevr-runtime");
    }
    const auto version = uint_of(root, "manifest_version");
    if (!version) return manifest_fail<VerifiedManifest>("SCHEMA", "manifest_version is not a whole number");
    const std::uint64_t floor_version = std::max(stored.highest_version, kMinManifestVersion);
    if (*version < floor_version) {
        return manifest_fail<VerifiedManifest>("ROLLBACK", "manifest_version went down: got " + std::to_string(*version)
                                               + ", have " + std::to_string(floor_version));
    }
    const auto expires = str_of(root, "expires");
    if (!expires || !is_utc_timestamp(*expires)) return manifest_fail<VerifiedManifest>("EXPIRES", "expires is not a UTC time");
    if (!(utc_timestamp(now) < *expires)) {
        return manifest_fail<VerifiedManifest>("EXPIRED", "the update information is stale since " + *expires
                                               + "; check the clock or try later");
    }

    VerifiedManifest out;
    out.manifest_version = *version;
    out.expires = *expires;
    if (yyjson_val* revoked = yyjson_obj_get(root, "revoked_keys")) {
        if (!yyjson_is_arr(revoked)) return manifest_fail<VerifiedManifest>("REVOKED", "revoked_keys is not a list of strings");
        std::size_t idx, max;
        yyjson_val* k;
        yyjson_arr_foreach(revoked, idx, max, k) {
            if (!yyjson_is_str(k)) return manifest_fail<VerifiedManifest>("REVOKED", "revoked_keys is not a list of strings");
            out.revoked_key_ids_hex.emplace_back(yyjson_get_str(k), yyjson_get_len(k));
        }
    }
    yyjson_val* channels = yyjson_obj_get(root, "channels");
    yyjson_val* releases = yyjson_obj_get(root, "releases");
    if (!yyjson_is_obj(channels) || !yyjson_is_obj(releases)) {
        return manifest_fail<VerifiedManifest>("SCHEMA", "channels or releases is not an object");
    }
    std::size_t idx, max;
    yyjson_val *key, *val;
    yyjson_obj_foreach(channels, idx, max, key, val) {
        if (yyjson_is_str(val)) out.channels.emplace(yyjson_get_str(key), std::string(yyjson_get_str(val), yyjson_get_len(val)));
    }
    yyjson_obj_foreach(releases, idx, max, key, val) {
        auto release = parse_release(yyjson_get_str(key), val);
        if (!release.ok()) {
            return Result<VerifiedManifest>(std::vector<Diagnostic>(release.diagnostics().begin(), release.diagnostics().end()));
        }
        out.releases.emplace(yyjson_get_str(key), std::move(release.value()));
    }
    out.bytes.assign(bytes.begin(), bytes.end());
    return out;
}

Status write_replacing(const fs::path& path, std::span<const std::uint8_t> bytes) {
    fs::path temp = path;
    temp += ".new";
    Status written = fs_bytes::write_all_bytes(temp, bytes);
    if (!written.ok()) return written;
    std::error_code ec;
    fs::rename(temp, path, ec);
    if (ec) return fail_status("NEVR.STATE.WRITE", "Cannot replace " + path_utf8(path) + ": " + ec.message());
    return {};
}

std::span<const std::uint8_t> as_bytes(std::string_view s) {
    return {reinterpret_cast<const std::uint8_t*>(s.data()), s.size()};
}

// state\check_cache.txt: key=value lines (the time of the last check, its result, GitHub's ETags).
struct CheckCache {
    std::int64_t checked = 0;
    std::string result, stable, github_etag, github_latest_etag, github_latest_tag, github_agrees;
};

std::string one_line(std::string s) {
    s.erase(std::remove_if(s.begin(), s.end(), [](char c) { return c == '\r' || c == '\n'; }), s.end());
    return s;
}

CheckCache read_cache(const fs::path& state_dir) {
    CheckCache cache;
    auto bytes = fs_bytes::read_all_bytes(state_dir / "check_cache.txt");
    if (!bytes.ok()) return cache;
    std::string_view text(reinterpret_cast<const char*>(bytes.value().data()), bytes.value().size());
    while (!text.empty()) {
        const std::size_t end = text.find('\n');
        std::string_view line = text.substr(0, end);
        text.remove_prefix(end == std::string_view::npos ? text.size() : end + 1);
        const std::size_t eq = line.find('=');
        if (eq == std::string_view::npos) continue;
        const std::string_view k = line.substr(0, eq);
        const std::string v(line.substr(eq + 1));
        if (k == "checked") cache.checked = std::strtoll(v.c_str(), nullptr, 10);
        else if (k == "result") cache.result = v;
        else if (k == "stable") cache.stable = v;
        else if (k == "github_etag") cache.github_etag = v;
        else if (k == "github_latest_etag") cache.github_latest_etag = v;
        else if (k == "github_latest_tag") cache.github_latest_tag = v;
        else if (k == "github_agrees") cache.github_agrees = v;
    }
    return cache;
}

void write_cache(const fs::path& state_dir, const CheckCache& cache) {
    const std::string text = "checked=" + std::to_string(cache.checked) + "\nresult=" + one_line(cache.result)
        + "\nstable=" + one_line(cache.stable) + "\ngithub_etag=" + one_line(cache.github_etag)
        + "\ngithub_latest_etag=" + one_line(cache.github_latest_etag) + "\ngithub_latest_tag=" + one_line(cache.github_latest_tag)
        + "\ngithub_agrees=" + one_line(cache.github_agrees) + "\n";
    std::error_code ec;
    fs::create_directories(state_dir, ec);
    (void)write_replacing(state_dir / "check_cache.txt", as_bytes(text));
}

std::int64_t unix_seconds(std::chrono::system_clock::time_point t) {
    return std::chrono::duration_cast<std::chrono::seconds>(t.time_since_epoch()).count();
}

// One GitHub API document, refreshed with If-None-Match against a cached copy; nullopt when unreachable.
std::optional<std::vector<std::uint8_t>> github_document(const TrustSeams& seams, std::string_view url, const fs::path& cached,
                                                         std::string& etag) {
    auto previous = fs_bytes::read_all_bytes(cached);
    const std::string send_etag = previous.ok() ? etag : std::string();
    auto response = seam_fetch(seams, url, 4u << 20, false, send_etag);
    if (!response.ok()) return std::nullopt;
    if (response.value().status == 304 && previous.ok()) return previous.value();
    if (response.value().status != 200) return std::nullopt;
    etag = response.value().etag;
    std::error_code ec;
    fs::create_directories(cached.parent_path(), ec);
    (void)write_replacing(cached, response.value().body);
    return std::move(response.value().body);
}

std::optional<std::string> latest_tag_of(std::span<const std::uint8_t> latest_json) {
    const Doc doc = parse_json(latest_json);
    yyjson_val* root = doc ? yyjson_doc_get_root(doc.get()) : nullptr;
    return yyjson_is_obj(root) ? str_of(root, "tag_name") : std::nullopt;
}

}  // namespace

const Artifact* Release::find(std::string_view kind) const {
    for (const auto& a : artifacts) {
        if (a.kind == kind) return &a;
    }
    return nullptr;
}

std::optional<GitHubAsset> find_github_asset(std::span<const std::uint8_t> releases_json, std::string_view tag,
                                             std::string_view asset_name) {
    const Doc doc = parse_json(releases_json);
    yyjson_val* root = doc ? yyjson_doc_get_root(doc.get()) : nullptr;
    if (!yyjson_is_arr(root)) return std::nullopt;
    std::size_t idx, max;
    yyjson_val* release;
    yyjson_arr_foreach(root, idx, max, release) {
        if (str_of(release, "tag_name") != tag) continue;
        yyjson_val* assets = yyjson_obj_get(release, "assets");
        std::size_t aidx, amax;
        yyjson_val* asset;
        yyjson_arr_foreach(assets, aidx, amax, asset) {
            if (str_of(asset, "name") != asset_name) continue;
            return GitHubAsset{str_of(asset, "digest").value_or(""), str_of(asset, "browser_download_url").value_or("")};
        }
    }
    return std::nullopt;
}

Result<VerifiedManifest> verify_manifest_before_store(std::span<const std::uint8_t> bytes, std::string_view sig_text,
                                                      std::span<const PinnedKey> pins, const ManifestState& stored,
                                                      std::chrono::system_clock::time_point now) {
    if (bytes.size() > kManifestMaxBytes || sig_text.size() > kSignatureMaxBytes) {
        return manifest_fail<VerifiedManifest>("SIZE", "manifest.json is over 1 MiB or its signature over 1 KiB");
    }
    switch (verify_minisign(bytes, sig_text, pins, stored.revoked_key_ids_hex)) {
        case SigCheck::Ok: break;
        case SigCheck::Malformed: return manifest_fail<VerifiedManifest>("SIGNATURE", "the signature file is malformed");
        case SigCheck::UnknownKey: return manifest_fail<VerifiedManifest>("SIGNATURE", "the signing key is not pinned");
        case SigCheck::RevokedKey: return manifest_fail<VerifiedManifest>("SIGNATURE", "the signing key is revoked");
        case SigCheck::WrongAlgorithm: return manifest_fail<VerifiedManifest>("SIGNATURE", "the signature algorithm is not ED (hashed)");
        case SigCheck::BadSignature: return manifest_fail<VerifiedManifest>("SIGNATURE", "the signature does not verify");
        case SigCheck::BadTrustedComment: return manifest_fail<VerifiedManifest>("SIGNATURE", "the trusted comment signature does not verify");
    }
    return parse_manifest_body(bytes, stored, now);
}

Status check_channel_and_artifact(const VerifiedManifest& m) {
    const auto stable = m.channels.find("stable");
    if (stable == m.channels.end()) return fail_status("NEVR.MANIFEST.CHANNEL", "nevr's release manifest names no stable channel.");
    if (!parse_version(stable->second)) {
        return fail_status("NEVR.MANIFEST.CHANNEL", "The stable channel names " + stable->second + ", which is not X.Y.Z.");
    }
    const auto release = m.releases.find(stable->second);
    if (release == m.releases.end()) {
        return fail_status("NEVR.MANIFEST.CHANNEL", "The stable channel names " + stable->second + ", which is not in releases.");
    }
    std::size_t zips = 0;
    for (const auto& a : release->second.artifacts) zips += a.kind == "windows-zip" ? 1 : 0;
    const Artifact* zip = release->second.find("windows-zip");
    if (zips != 1) {
        return fail_status("NEVR.MANIFEST.ARTIFACT", "Release " + stable->second + " has no windows-zip artifact, or lists it twice.");
    }
    if (!artifact_path_is_valid(zip->path, stable->second, zip->kind) || !is_sha256_hex(zip->sha256) || zip->size == 0) {
        return fail_status("NEVR.MANIFEST.ARTIFACT", "The windows-zip artifact of " + stable->second + " has a path, sha256 or size "
                           "that is not allowed: " + zip->path, zip->path);
    }
    return {};
}

Result<VerifiedManifest> verify_manifest(std::span<const std::uint8_t> bytes, std::string_view sig_text,
                                         std::span<const PinnedKey> pins, const ManifestState& stored,
                                         std::chrono::system_clock::time_point now) {
    auto manifest = verify_manifest_before_store(bytes, sig_text, pins, stored, now);
    if (!manifest.ok()) return manifest;
    Status channel = check_channel_and_artifact(manifest.value());
    if (!channel.ok()) return Result<VerifiedManifest>(std::vector<Diagnostic>(channel.diagnostics().begin(), channel.diagnostics().end()));
    return manifest;
}

Result<StoredState> read_stored_state(const fs::path& state_dir) {
    const fs::path file = state_dir / "state.json";
    std::error_code ec;
    const auto status = fs::symlink_status(file, ec);
    if (status.type() == fs::file_type::not_found && (!fs::exists(state_dir, ec) || fs::is_directory(state_dir, ec))) {
        return StoredState{};
    }
    auto bytes = fs_bytes::read_all_bytes(file);
    const auto unreadable = [&] {
        return fail<StoredState>("NEVR.STATE.UNREADABLE", path_utf8(file) + " exists but is not a state file; nothing is "
                                 "trusted until it is repaired or removed.", path_utf8(file));
    };
    if (!bytes.ok()) return unreadable();
    const Doc doc = parse_json(bytes.value());
    yyjson_val* root = doc ? yyjson_doc_get_root(doc.get()) : nullptr;
    if (!yyjson_is_obj(root)) return unreadable();
    StoredState out;
    if (yyjson_obj_get(root, "highest_manifest_version")) {
        const auto v = uint_of(root, "highest_manifest_version");
        if (!v) return unreadable();
        out.state.highest_version = *v;
    }
    if (yyjson_val* revoked = yyjson_obj_get(root, "revoked_keys")) {
        if (!yyjson_is_arr(revoked)) return unreadable();
        std::size_t idx, max;
        yyjson_val* k;
        yyjson_arr_foreach(revoked, idx, max, k) {
            if (!yyjson_is_str(k)) return unreadable();
            out.state.revoked_key_ids_hex.emplace_back(yyjson_get_str(k), yyjson_get_len(k));
        }
    }
    if (yyjson_val* sha = yyjson_obj_get(root, "last_manifest_sha256")) {
        if (!yyjson_is_str(sha)) return unreadable();
        out.last_manifest_sha256 = yyjson_get_str(sha);
    }
    return out;
}

std::optional<std::vector<std::uint8_t>> read_stored_manifest(const fs::path& state_dir, const StoredState& stored) {
    if (stored.last_manifest_sha256.empty()) return std::nullopt;
    auto bytes = fs_bytes::read_all_bytes(state_dir / "manifest.json");
    if (!bytes.ok() || hex_lower(sha256_of(bytes.value())) != stored.last_manifest_sha256) return std::nullopt;
    return std::move(bytes.value());
}

ManifestState load_manifest_state(const fs::path& state_dir) {
    auto stored = read_stored_state(state_dir);
    if (stored.ok()) return stored.value().state;
    // An unreadable state must not become a fresh install: no manifest version can pass this floor.
    ManifestState closed;
    closed.highest_version = UINT64_MAX;
    return closed;
}

Status store_manifest_state(const fs::path& state_dir, const VerifiedManifest& m) {
    auto stored = read_stored_state(state_dir);
    if (!stored.ok()) return Status(std::vector<Diagnostic>(stored.diagnostics().begin(), stored.diagnostics().end()));
    if (m.manifest_version < stored.value().state.highest_version) {
        return fail_status("NEVR.STATE.ROLLBACK", "Refusing to store manifest_version " + std::to_string(m.manifest_version)
                           + " below the stored " + std::to_string(stored.value().state.highest_version) + ".");
    }
    std::vector<std::string> revoked = stored.value().state.revoked_key_ids_hex;
    for (const auto& k : m.revoked_key_ids_hex) revoked.push_back(k);
    std::sort(revoked.begin(), revoked.end());
    revoked.erase(std::unique(revoked.begin(), revoked.end()), revoked.end());

    std::error_code ec;
    fs::create_directories(state_dir, ec);
    if (ec) return fail_status("NEVR.STATE.WRITE", "Cannot create " + path_utf8(state_dir) + ": " + ec.message());
    Status manifest = write_replacing(state_dir / "manifest.json", m.bytes);
    if (!manifest.ok()) return manifest;
    // Key ids are hex, so they need no JSON escaping; anything else is dropped rather than written raw.
    std::string json = "{ \"highest_manifest_version\": " + std::to_string(m.manifest_version) + ", \"revoked_keys\": [";
    bool first = true;
    for (const auto& k : revoked) {
        if (k.empty() || k.find_first_not_of("0123456789abcdefABCDEF") != std::string::npos) continue;
        json += (first ? "\"" : ", \"") + k + "\"";
        first = false;
    }
    json += "], \"last_manifest_sha256\": \"" + hex_lower(sha256_of(m.bytes)) + "\" }\n";
    return write_replacing(state_dir / "state.json", as_bytes(json));
}

LatestCheck check_latest(const TrustSeams& seams, const fs::path& state_dir, std::chrono::system_clock::time_point now,
                         bool force) {
    LatestCheck out;
    auto stored = read_stored_state(state_dir);
    if (!stored.ok()) {
        out.state = LatestCheck::State::Unverified;
        out.notes.push_back(first_message(stored.diagnostics()));
        return out;
    }
    CheckCache cache = read_cache(state_dir);
    const std::int64_t now_s = unix_seconds(now);

    const bool fresh = cache.result == "Verified" && now_s >= cache.checked && now_s - cache.checked < 24 * 3600;
    if (!force && fresh) {
        if (auto bytes = read_stored_manifest(state_dir, stored.value())) {
            auto manifest = parse_manifest_body(*bytes, stored.value().state, now);
            if (manifest.ok() && check_channel_and_artifact(manifest.value()).ok()) {
                out.state = LatestCheck::State::Verified;
                out.stable = manifest.value().channels.at("stable");
                out.manifest = std::move(manifest.value());
                out.github_latest_tag = cache.github_latest_tag;
                if (cache.github_agrees == "yes") out.github_digest_agrees = true;
                if (cache.github_agrees == "no") out.github_digest_agrees = false;
                out.notes.push_back("Checked within the last 24 hours; showing that verified result.");
                return out;
            }
        }
    }

    const std::string base = seams.base_url;
    auto manifest_response = seam_fetch(seams, base + "manifest.json", kManifestMaxBytes, false);
    auto sig_response = seam_fetch(seams, base + "manifest.json.sig", kSignatureMaxBytes, false);
    auto releases = github_document(seams, kGitHubReleasesApi, state_dir / "github_releases.json", cache.github_etag);
    if (auto latest = github_document(seams, kGitHubLatestApi, state_dir / "github_latest.json", cache.github_latest_etag)) {
        out.github_latest_tag = latest_tag_of(*latest).value_or("");
    }
    cache.checked = now_s;
    cache.github_latest_tag = out.github_latest_tag;
    cache.github_agrees.clear();
    cache.stable.clear();

    const bool manifest_reached = manifest_response.ok() && manifest_response.value().status == 200 && sig_response.ok()
        && sig_response.value().status == 200;
    if (!manifest_reached) {
        out.state = LatestCheck::State::Offline;
        if (!out.github_latest_tag.empty()) {
            out.notes.push_back("GitHub lists " + out.github_latest_tag + "; nevr's signed channel cannot be reached, so "
                                "nothing will be installed.");
        } else {
            out.notes.push_back("nevr's release channel cannot be reached; nothing is installed or changed until it can.");
        }
        cache.result = "Offline";
        write_cache(state_dir, cache);
        return out;
    }

    const auto& body = manifest_response.value().body;
    const auto& sig = sig_response.value().body;
    const std::string_view sig_text(reinterpret_cast<const char*>(sig.data()), sig.size());
    auto refuse = [&](std::span<const Diagnostic> why) {
        out.state = LatestCheck::State::Unverified;
        out.manifest.reset();
        out.notes.push_back(first_message(why) + " Nothing will be installed.");
        cache.result = "Unverified";
        write_cache(state_dir, cache);
        return out;
    };
    auto manifest = verify_manifest_before_store(body, sig_text, seams.pins, stored.value().state, now);
    if (!manifest.ok()) return refuse(manifest.diagnostics());
    const std::string sha = hex_lower(sha256_of(body));
    const StoredState& s = stored.value();
    if (manifest.value().manifest_version == s.state.highest_version && s.state.highest_version > 0
        && !s.last_manifest_sha256.empty() && sha != s.last_manifest_sha256) {
        const Diagnostic d = blocking("NEVR.MANIFEST.ROLLBACK", "nevr's release manifest is refused: the same manifest_version "
                                      "with different bytes.");
        return refuse(std::span<const Diagnostic>(&d, 1));
    }
    Status saved = store_manifest_state(state_dir, manifest.value());
    if (!saved.ok()) return refuse(saved.diagnostics());
    Status channel = check_channel_and_artifact(manifest.value());
    if (!channel.ok()) return refuse(channel.diagnostics());

    out.state = LatestCheck::State::Verified;
    out.stable = manifest.value().channels.at("stable");
    const Artifact* zip = manifest.value().releases.at(out.stable).find("windows-zip");
    out.manifest = std::move(manifest.value());
    cache.stable = out.stable;
    if (releases) {
        const auto asset = find_github_asset(*releases, "v" + out.stable, zip->name);
        const bool agrees = asset && asset->digest == "sha256:" + zip->sha256;
        out.github_digest_agrees = agrees;
        cache.github_agrees = agrees ? "yes" : "no";
        if (!agrees) {
            out.notes.push_back("Sources disagree: GitHub's v" + out.stable + " asset does not carry the sha256 nevr's signed "
                                "manifest names, so no install is offered.");
        }
    } else {
        cache.github_agrees = "unknown";
        out.notes.push_back("GitHub cannot be reached; v" + out.stable + " was verified on nevr's signed manifest alone.");
    }
    if (!out.github_latest_tag.empty() && out.github_latest_tag != "v" + out.stable) {
        out.notes.push_back("GitHub marks " + out.github_latest_tag + " as Latest; nevr's signed stable channel names v"
                            + out.stable + ", which EchoConstruct follows.");
    }
    cache.result = "Verified";
    write_cache(state_dir, cache);
    return out;
}

}  // namespace echo::nevr
