#include <ui/publish_cdn.hpp>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <bcrypt.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <functional>
#include <utility>

#include <echo/distribution/install_detect.hpp>
#include <echo/distribution/kfclvl_format.hpp>
#include <echo/distribution/stock_facts.hpp>
#include <echo/foundation/planted_text.hpp>
#include <echo/foundation/primitives.hpp>
#include <echo/foundation/stream_sinks.hpp>
#include <echo/foundation/work_counters.hpp>
#include <echo/mcp/json.hpp>
#include <echo/publish/git_tree.hpp>
#include <echo/publish/publish.hpp>
#include <echo/publish/signing.hpp>
#include <echo/quest/export_context.hpp>
#include <ui/editor_stock_facts.hpp>
#include <ui/play_job.hpp>
#include <ui/text_fingerprint.hpp>
#include <ui/names.hpp>

namespace echo::ui {
namespace fs = std::filesystem;

namespace {

Diagnostic blocking(std::string_view code, std::string message, std::string subject = {}) {
    return {Severity::Blocking, std::string(code), std::move(message), std::move(subject), {}};
}

template <class R>
std::vector<Diagnostic> diagnostics_of(const R& r) {
    return {r.diagnostics().begin(), r.diagnostics().end()};
}

std::vector<Diagnostic> non_blocking(std::span<const Diagnostic> all) {
    std::vector<Diagnostic> out;
    for (const Diagnostic& d : all) {
        if (d.severity != Severity::Blocking) out.push_back(d);
    }
    return out;
}

// The seed must not outlive its use; volatile keeps the stores from being dropped as dead.
void wipe(publish::SigningKey& key) noexcept {
    volatile u8* seed = key.seed.data();
    for (std::size_t i = 0; i < key.seed.size(); ++i) seed[i] = 0;
}

nevrmap::Sha256 sha256_of(std::span<const u8> bytes) {
    const std::string hex = dist::digest_hex(dist::Digest::Sha256, bytes);
    nevrmap::Sha256   sha{};
    for (std::size_t i = 0; i < sha.size() && 2 * i + 1 < hex.size(); ++i) {
        static_cast<void>(std::from_chars(hex.data() + 2 * i, hex.data() + 2 * i + 2, sha[i], 16));
    }
    return sha;
}

std::optional<std::vector<unsigned long>> version_fields(std::string_view v) {
    std::vector<unsigned long> fields;
    while (true) {
        const std::size_t dot = v.find('.');
        const std::string_view part = v.substr(0, dot);
        unsigned long          n = 0;
        const auto [end, ec] = std::from_chars(part.data(), part.data() + part.size(), n);
        if (part.empty() || part.size() > 9 || ec != std::errc{} || end != part.data() + part.size()) return std::nullopt;
        fields.push_back(n);
        if (dot == std::string_view::npos) return fields;
        v.remove_prefix(dot + 1);
    }
}

std::string published_key(std::string_view channel, std::string_view map_id) { return std::string(channel) + "/" + std::string(map_id); }

// Counts what E2 finds already in the bucket and records what it writes, so the page shows both as they happen.
class RecordingStore final : public publish::BlobStore {
public:
    RecordingStore(publish::BlobStore& inner, CdnRun& run) : inner_(inner), run_(run) {}

    Result<bool> exists(std::string_view key) override {
        Result<bool> present = inner_.exists(key);
        if (present.has_value() && present.value() && key.starts_with("blobs/")) run_.already_there();
        return present;
    }
    Result<std::optional<publish::StoredObject>> get(std::string_view key) override { return inner_.get(key); }
    Status put(std::string_view key, std::span<const u8> bytes, std::string_view content_type, std::optional<std::string> if_match) override {
        Status wrote = inner_.put(key, bytes, content_type, std::move(if_match));
        if (wrote.ok()) run_.uploaded(std::string(key), bytes.size());
        return wrote;
    }
    Result<std::vector<std::string>> guild_ids() override { return inner_.guild_ids(); }

private:
    publish::BlobStore& inner_;
    CdnRun&             run_;
};

Diagnostic warning(std::string_view code, std::string message, std::string subject = {}) {
    return {Severity::Warning, std::string(code), std::move(message), std::move(subject), {}};
}
Diagnostic info(std::string_view code, std::string message) { return {Severity::Info, std::string(code), std::move(message), {}, {}}; }

std::string lowercase(std::string_view text) {
    std::string out(text);
    for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

bool is_lower_hex(std::string_view text, std::size_t size) {
    return text.size() == size && std::all_of(text.begin(), text.end(), [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
}

// The ini's staging.owner line: the 16 id bytes as 32 lower-case digits, read as two 16-digit halves. A line that does
// not spell its key back exactly is no id, so a hand-edited value never matches a mark the editor did not write.
std::optional<foundation::HexKey> staging_owner_of(std::string_view text) {
    if (!is_lower_hex(text, 32)) return std::nullopt;
    const std::optional<u64> high = foundation::parse_hex(text.substr(0, 16)), low = foundation::parse_hex(text.substr(16));
    if (!high || !low) return std::nullopt;
    std::array<u8, 16> bytes{};
    for (std::size_t i = 0; i < 8; ++i) {
        bytes[i] = static_cast<u8>(*high >> (56 - 8 * i));
        bytes[8 + i] = static_cast<u8>(*low >> (56 - 8 * i));
    }
    std::optional<foundation::HexKey> key = foundation::HexKey::bytes(bytes);
    return key && key->spells(text) ? key : std::nullopt;
}

std::string trimmed_lower(std::string_view text) {
    const std::size_t first = text.find_first_not_of(" \t");
    if (first == std::string_view::npos) return {};
    return lowercase(text.substr(first, text.find_last_not_of(" \t") - first + 1));
}

// R2's bucket rule is stricter than S3's: no dots.
bool valid_r2_bucket(std::string_view bucket) {
    return bucket.size() >= 3 && bucket.size() <= 63 && bucket.front() != '-' && bucket.back() != '-' &&
           std::all_of(bucket.begin(), bucket.end(), [](char c) { return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-'; });
}

bool is_jurisdiction(std::string_view name) { return std::ranges::find(kCdnJurisdictions, name) != std::end(kCdnJurisdictions); }

std::string r2_endpoint(const CdnRemoteSettings& remote) {
    if (!is_lower_hex(remote.account_id, 32) || !is_jurisdiction(remote.jurisdiction)) return {};
    return "https://" + remote.account_id + (remote.jurisdiction == "default" ? std::string() : "." + remote.jurisdiction) + ".r2.cloudflarestorage.com";
}

// A Rev 2a ini kept the R2 account only inside the endpoint it was typed into.
void migrate_r2_endpoint(CdnRemoteSettings& remote) {
    if (remote.preset != "r2" || !remote.account_id.empty()) return;
    std::string endpoint = lowercase(remote.s3.endpoint);
    if (endpoint.ends_with('/')) endpoint.pop_back();
    constexpr std::string_view kScheme = "https://", kSuffix = ".r2.cloudflarestorage.com";
    if (!endpoint.starts_with(kScheme) || !endpoint.ends_with(kSuffix) || endpoint.size() <= kScheme.size() + kSuffix.size()) return;
    const std::string_view host = std::string_view(endpoint).substr(kScheme.size(), endpoint.size() - kScheme.size() - kSuffix.size());
    const std::size_t      dot = host.find('.');
    const std::string_view account = host.substr(0, dot), jurisdiction = dot == std::string_view::npos ? "default" : host.substr(dot + 1);
    if (!is_lower_hex(account, 32) || (jurisdiction == "default" && dot != std::string_view::npos) || !is_jurisdiction(jurisdiction)) return;
    remote.account_id = std::string(account);
    remote.jurisdiction = std::string(jurisdiction);
}

// nevr's NormalizeCdnBase (quest_config.cpp): https only, a host, and no name, password, query, fragment or space.
bool valid_public_url(std::string_view url) {
    constexpr std::string_view kScheme = "https://";
    if (!url.starts_with(kScheme) || url.find_first_of("?#@ \t\r\n\\") != std::string_view::npos) return false;
    const std::string_view rest = url.substr(kScheme.size());
    return !rest.empty() && rest.front() != '/';
}

std::string with_slash(std::string text) {
    if (!text.empty() && text.back() != '/') text += '/';
    return text;
}

constexpr std::string_view kTargetFormatName = "echo-publish-target";

bool holds_credential_key(const mcp::Json& value) {
    if (value.is_object()) {
        for (const std::string& key : value.keys())
            if (is_cdn_credential_field(key) || holds_credential_key(value[key])) return true;
    }
    if (value.is_array()) {
        for (std::size_t i = 0; i < value.size(); ++i)
            if (holds_credential_key(value[i])) return true;
    }
    return false;
}

// The one reader of publish_target.json. Its refusals never quote the file, so a key file fed to Import stays unread.
Result<mcp::Json> read_target_file(const fs::path& path) {
    const auto refuse = [](std::string why) { return Result<mcp::Json>(std::vector<Diagnostic>{blocking(kCdnTargetFormat, std::move(why))}); };
    std::error_code ec;
    const std::uintmax_t size = fs::file_size(path, ec);
    if (ec) return refuse("The publish target file could not be read.");
    if (size > kCdnTargetFileMax) return refuse("This file is not a publish target: a publish target is at most 16 KiB.");
    Result<std::vector<u8>> bytes = fs_bytes::read_all_bytes(path);
    if (!bytes.has_value()) return refuse("The publish target file could not be read.");
    if (bytes.value().size() > kCdnTargetFileMax) return refuse("This file is not a publish target: a publish target is at most 16 KiB.");
    std::optional<mcp::Json> json = mcp::Json::parse(std::string_view(reinterpret_cast<const char*>(bytes.value().data()), bytes.value().size()));
    if (!json || !json->is_object()) return refuse("This file is not a publish target: it is not a JSON object.");
    return std::move(*json);
}

CdnFieldValue ini_field_value(std::string_view field, const std::string& value) {
    if (field == "remote.enabled") return value == "1";
    if (field == "remote.parallel") {
        unsigned n = 0;
        const auto [end, ec] = std::from_chars(value.data(), value.data() + value.size(), n);
        return ec == std::errc{} && end == value.data() + value.size() ? static_cast<double>(n) : -1.0;
    }
    return value;
}

std::string ini_text(const CdnFieldValue& value) {
    if (const bool* flag = std::get_if<bool>(&value)) return *flag ? "1" : "0";
    if (const double* number = std::get_if<double>(&value)) return std::to_string(static_cast<unsigned>(*number));
    return std::get<std::string>(value);
}

std::optional<std::chrono::system_clock::time_point> parse_expires(std::string_view s) {
    if (s.size() != 20 || s[4] != '-' || s[7] != '-' || s[10] != 'T' || s[13] != ':' || s[16] != ':' || s[19] != 'Z') return std::nullopt;
    const auto number = [s](std::size_t at, std::size_t n) -> std::optional<int> {
        int value = 0;
        const auto [end, ec] = std::from_chars(s.data() + at, s.data() + at + n, value);
        return ec == std::errc{} && end == s.data() + at + n ? std::optional<int>(value) : std::nullopt;
    };
    const auto y = number(0, 4), mo = number(5, 2), d = number(8, 2), h = number(11, 2), mi = number(14, 2), se = number(17, 2);
    if (!y || !mo || !d || !h || !mi || !se) return std::nullopt;
    const std::chrono::year_month_day date{std::chrono::year{*y}, std::chrono::month{static_cast<unsigned>(*mo)}, std::chrono::day{static_cast<unsigned>(*d)}};
    if (!date.ok() || *h > 23 || *mi > 59 || *se > 60) return std::nullopt;
    return std::chrono::sys_days{date} + std::chrono::hours{*h} + std::chrono::minutes{*mi} + std::chrono::seconds{*se};
}

std::string megabytes(u64 bytes) {
    char text[32];
    std::snprintf(text, sizeof text, "%.1f MB", static_cast<double>(bytes) / (1024.0 * 1024.0));
    return text;
}

bool has_code(std::span<const Diagnostic> findings, std::string_view code) {
    return std::any_of(findings.begin(), findings.end(), [code](const Diagnostic& d) { return d.code == code; });
}

std::string powershell_quoted(std::string_view text) {
    std::string out = "'";
    for (const char c : text) out += c == '\'' ? std::string("''") : std::string(1, c);
    return out + "'";
}

// Case-insensitive, after resolving what exists: a path under `folder` (or the folder itself).
bool is_inside(const fs::path& path, const fs::path& folder) {
    std::error_code ec;
    const fs::path p = fs::weakly_canonical(path, ec);
    if (ec) return true;
    const fs::path f = fs::weakly_canonical(folder, ec);
    if (ec) return true;
    const fs::path relative = fs::path(lowercase(echo::path_utf8(p))).lexically_relative(fs::path(lowercase(echo::path_utf8(f))));
    return !relative.empty() && *relative.begin() != "..";
}

// The path with links and junctions resolved (canonical goes through GetFinalPathNameByHandleW), in Windows' case-insensitive
// form; nullopt when it cannot be resolved.
std::optional<std::wstring> resolved_folded(const fs::path& path) {
    std::error_code ec;
    std::wstring text = fs::weakly_canonical(path, ec).wstring();
    if (ec || text.empty()) return std::nullopt;
    CharUpperBuffW(text.data(), static_cast<DWORD>(text.size()));
    while (text.size() > 3 && (text.back() == L'\\' || text.back() == L'/')) text.pop_back();
    return text;
}

bool folded_within(const std::wstring& inner, const std::wstring& outer) {
    if (!inner.starts_with(outer)) return false;
    return inner.size() == outer.size() || outer.back() == L'\\' || inner[outer.size()] == L'\\';
}

// Either path holds the other (or they are one folder). A path that cannot be resolved overlaps everything.
bool folders_overlap(const fs::path& a, const fs::path& b, bool both_ways = true) {
    const std::optional<std::wstring> x = resolved_folded(a), y = resolved_folded(b);
    if (!x || !y) return true;
    return folded_within(*x, *y) || (both_ways && folded_within(*y, *x));
}

bool is_reparse_point(const fs::path& path) {
    const DWORD attributes = GetFileAttributesW(path.c_str());
    return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
}

}  // namespace

// ── The hosted bucket's settings (CDN_UPLOAD_DESIGN §4.6, §5.6) ─────────────────────────────────

publish::S3Settings resolve_remote_target(const CdnRemoteSettings& remote) {
    publish::S3Settings s3 = remote.s3;
    if (remote.preset != "r2") return s3;
    s3.endpoint = r2_endpoint(remote);
    s3.region = "auto";
    s3.addressing = g_cdn_ui_mutant == "r2-virtual" ? publish::S3Settings::Addressing::Virtual : publish::S3Settings::Addressing::Path;
    return s3;
}

bool remote_target_configured(const CdnRemoteSettings& remote) {
    if (remote.preset == "r2" && !valid_r2_bucket(remote.s3.bucket)) return false;
    return publish::validate(resolve_remote_target(remote)).ok();
}

bool cdn_hosted_on(const CdnRemoteSettings& remote) { return remote.enabled && remote_target_configured(remote); }

CdnRemoteControls cdn_remote_controls(const CdnRemoteSettings& remote) {
    const bool configured = remote_target_configured(remote) || g_cdn_ui_mutant == "optin-show";
    return {!configured, configured, configured && remote.enabled};
}

publish::CredSource cdn_credential_source(const CdnRemoteSettings& remote) {
    if (!cdn_hosted_on(remote) && g_cdn_ui_mutant != "optin-cred-read") return publish::CredSource::None;
    return publish::credential_source(resolve_remote_target(remote));
}

std::string player_base_url(const CdnRemoteSettings& remote, std::string_view channel) {
    if (remote.public_url.empty() || channel.empty()) return {};
    const std::string url = with_slash(remote.public_url) + with_slash(remote.s3.prefix) + std::string(channel) + "/";
    return url.size() <= kCdnPlayerBaseUrlMax && valid_public_url(url) ? url : std::string();
}

CdnTargetFile publish_target_file_kind(const fs::path& path) {
    std::error_code      ec;
    const fs::file_status status = fs::symlink_status(path, ec);
    if (status.type() == fs::file_type::not_found) return CdnTargetFile::Absent;
    if (ec || !fs::is_regular_file(status)) return CdnTargetFile::Other;
    const Result<mcp::Json> json = read_target_file(path);
    return json.has_value() && json.value()["format"].as_string() == kTargetFormatName ? CdnTargetFile::Target : CdnTargetFile::Other;
}

Status import_publish_target(CdnRemoteSettings& remote, const fs::path& path) {
    Result<mcp::Json> read = read_target_file(path);
    if (!read.has_value()) return Status(diagnostics_of(read));
    const mcp::Json& json = read.value();
    if (holds_credential_key(json) && g_cdn_ui_mutant != "target-accept-secret") {
        return Status({blocking(kCdnTargetSecret, "This file holds a secret. Delete it and ask for a new token; the editor never reads secrets from files.")});
    }
    const auto format = [](std::string why) { return Status({blocking(kCdnTargetFormat, std::move(why))}); };
    if (json["format"].as_string() != kTargetFormatName || !json["version"].is_number() || json["version"].as_number() != 1.0) {
        return format("This file is not a publish target this editor reads (format echo-publish-target, version 1).");
    }
    const std::string& preset = json["preset"].as_string();
    if (preset.empty()) return format("The publish target names no host preset.");
    const bool r2 = preset == "r2";
    // Applied in this order so a generic preset's template is overwritten by the file's own endpoint and region.
    static constexpr std::pair<std::string_view, std::string_view> kFields[] = {
        {"preset", "remote.preset"},         {"endpoint", "remote.endpoint"}, {"region", "remote.region"},
        {"addressing", "remote.addressing"}, {"account_id", "remote.account_id"}, {"jurisdiction", "remote.jurisdiction"},
        {"bucket", "remote.bucket"},         {"prefix", "remote.prefix"},     {"public_url", "remote.public_url"}};
    const auto r2_only = [](std::string_view key) { return key == "account_id" || key == "jurisdiction"; };
    const auto generic_only = [](std::string_view key) { return key == "endpoint" || key == "region" || key == "addressing"; };
    for (const std::string& key : json.keys()) {
        if (key == "format" || key == "version") continue;
        const bool known = std::ranges::any_of(kFields, [&](const auto& f) { return f.first == key; }) && !(r2 ? generic_only(key) : r2_only(key));
        if (!known) return format("This file has a field a publish target for this host never has.");
        if (!json[key].is_string()) return Status({blocking(kCdnTargetField, "The publish target's " + key + " must be text.")});
    }
    CdnRemoteSettings next;
    next.parallel = remote.parallel;
    for (const auto& [key, field] : kFields) {
        const mcp::Json& value = json[key];
        if (value.is_null()) continue;
        if (Status set = set_cdn_remote_field(next, field, value.as_string()); !set.ok()) {
            const std::string& why = set.diagnostics().front().message;
            return Status({blocking(kCdnTargetField, "The publish target's " + std::string(key) + " is refused: " + why.substr(why.find(": ") + 2))});
        }
    }
    if (!remote_target_configured(next)) {
        return Status({blocking(kCdnTargetField, std::string("The publish target is incomplete: it needs ") +
                                                     (r2 ? "an account ID and a storage name." : "an endpoint, a region and a storage name."))});
    }
    next.enabled = true;
    remote = std::move(next);
    return {};
}

Status export_publish_target(const CdnRemoteSettings& remote, const fs::path& path) {
    if (!remote_target_configured(remote)) return Status({blocking(kCdnTargetField, "Set up publishing first: there is no complete target to export.")});
    if (path.empty()) return Status({blocking(kCdnTargetField, "Choose where to save the publish target.")});
    if (publish_target_file_kind(path) == CdnTargetFile::Other && g_cdn_ui_mutant != "export-clobber") {
        return Status({blocking(kCdnTargetFormat, echo::path_utf8(path) + " is not a publish target, so the editor never replaces it. Choose another name.")});
    }
    mcp::Json json;
    json.set("format", mcp::Json(kTargetFormatName));
    json.set("version", mcp::Json(std::int64_t{1}));
    json.set("preset", mcp::Json(remote.preset.empty() ? std::string("other") : remote.preset));
    if (remote.preset == "r2") {
        json.set("account_id", mcp::Json(remote.account_id));
        json.set("jurisdiction", mcp::Json(remote.jurisdiction));
    } else {
        json.set("endpoint", mcp::Json(remote.s3.endpoint));
        json.set("region", mcp::Json(remote.s3.region));
        json.set("addressing", mcp::Json(kCdnAddressingNames[static_cast<std::size_t>(remote.s3.addressing)]));
    }
    json.set("bucket", mcp::Json(remote.s3.bucket));
    if (!remote.s3.prefix.empty()) json.set("prefix", mcp::Json(remote.s3.prefix));
    if (!remote.public_url.empty()) json.set("public_url", mcp::Json(remote.public_url));
    const std::string text = json.dump() + "\n";
    const fs::path    partial = fs::path(path).concat(L".partial");
    if (Status wrote = fs_bytes::write_all_bytes(partial, std::span(reinterpret_cast<const u8*>(text.data()), text.size())); !wrote.ok()) return wrote;
    std::error_code ec;
    fs::rename(partial, path, ec);
    if (ec) {
        fs::remove(partial, ec);
        return Status({blocking(kCdnTargetField, "The editor could not save the publish target to " + echo::path_utf8(path) + ".")});
    }
    return {};
}

void remove_publish_target(CdnRemoteSettings& remote) {
    CdnRemoteSettings cleared;
    cleared.parallel = remote.parallel;
    remote = std::move(cleared);
}

std::span<const CdnHostPreset> cdn_host_presets() {
    static constexpr CdnHostPreset kPresets[] = {
        {"r2", "Cloudflare R2", "https://<account>.r2.cloudflarestorage.com", "auto"},
        {"s3", "AWS S3", "https://s3.<region>.amazonaws.com", ""},
        {"b2", "Backblaze B2", "https://s3.<region>.backblazeb2.com", ""},
        {"wasabi", "Wasabi", "https://s3.<region>.wasabisys.com", ""},
        {"minio", "MinIO", "http://127.0.0.1:9000", "us-east-1"},
        {"other", "Other", "", ""},
    };
    return kPresets;
}

Status apply_cdn_host_preset(CdnRemoteSettings& remote, std::string_view key) {
    const std::span<const CdnHostPreset> presets = cdn_host_presets();
    const auto preset = std::find_if(presets.begin(), presets.end(), [key](const CdnHostPreset& p) { return p.key == key; });
    if (preset == presets.end()) return Status({blocking(kCdnRemoteField, "The host is one of r2, s3, b2, wasabi, minio or other.")});
    remote.preset = std::string(preset->key);
    if (preset->key == "other" || g_cdn_ui_mutant == "remote-preset") return {};
    remote.s3.endpoint = std::string(preset->endpoint);
    remote.s3.region = std::string(preset->region);
    return {};
}

bool is_cdn_credential_field(std::string_view name) {
    const std::string lower = lowercase(name);
    for (const char* word : {"secret", "access_key", "key_id", "credential", "session_token", "password", "token"}) {
        if (lower.find(word) != std::string::npos) return true;
    }
    return false;
}

CdnFieldValue cdn_remote_field(const CdnRemoteSettings& remote, std::string_view field) {
    if (field == "remote.enabled") return remote.enabled;
    if (field == "remote.preset") return remote.preset;
    if (field == "remote.endpoint") return remote.s3.endpoint;
    if (field == "remote.region") return remote.s3.region;
    if (field == "remote.bucket") return remote.s3.bucket;
    if (field == "remote.prefix") return remote.s3.prefix;
    if (field == "remote.addressing") return std::string(kCdnAddressingNames[static_cast<std::size_t>(remote.s3.addressing)]);
    if (field == "remote.parallel") return static_cast<double>(remote.parallel);
    if (field == "remote.account_id") return remote.account_id;
    if (field == "remote.jurisdiction") return remote.jurisdiction;
    if (field == "remote.public_url") return remote.public_url;
    return std::string();
}

Status set_cdn_remote_field(CdnRemoteSettings& remote, std::string_view field, const CdnFieldValue& value) {
    const auto refuse = [field](std::string why) { return Status({blocking(kCdnRemoteField, std::string(field) + ": " + std::move(why))}); };
    if (is_cdn_credential_field(field)) return refuse("credentials are set only in Publish > Set credentials..., never here.");
    if (field == "remote.enabled") {
        if (!std::holds_alternative<bool>(value)) return refuse("is true or false.");
        if (g_cdn_ui_mutant != "remote-enabled") remote.enabled = std::get<bool>(value);
        return {};
    }
    if (field == "remote.parallel") {
        const double* n = std::get_if<double>(&value);
        const bool    whole = n && *n == static_cast<double>(static_cast<long long>(*n));
        if (!whole || ((*n < 1 || *n > 8) && g_cdn_ui_mutant != "remote-parallel")) return refuse("is a whole number from 1 to 8.");
        remote.parallel = static_cast<unsigned>(*n);
        return {};
    }
    const std::string* text = std::get_if<std::string>(&value);
    if (!text) return refuse("is text.");
    if (field == "remote.preset") return text->empty() ? (remote.preset.clear(), Status{}) : apply_cdn_host_preset(remote, *text);
    if (field == "remote.addressing") {
        const auto at = std::find(std::begin(kCdnAddressingNames), std::end(kCdnAddressingNames), *text);
        if (at == std::end(kCdnAddressingNames)) return refuse("is auto, path or virtual.");
        if (g_cdn_ui_mutant != "remote-addressing") remote.s3.addressing = static_cast<publish::S3Settings::Addressing>(at - std::begin(kCdnAddressingNames));
        return {};
    }
    if (field == "remote.endpoint") {
        // A name or password in the endpoint would put a secret in the ini (§4.4).
        const std::size_t authority = text->find("://");
        const std::string_view host = std::string_view(*text).substr(authority == std::string::npos ? 0 : authority + 3);
        if (host.substr(0, host.find('/')).find('@') != std::string_view::npos && g_cdn_ui_mutant != "remote-endpoint") {
            return refuse("The endpoint must be https://... with no name or password in it.");
        }
        remote.s3.endpoint = *text;
        return {};
    }
    if (field == "remote.region") {
        if (g_cdn_ui_mutant != "remote-region") remote.s3.region = *text;
        return {};
    }
    if (field == "remote.bucket") {
        if (remote.preset == "r2" && !text->empty() && !valid_r2_bucket(*text)) {
            return refuse("An R2 storage name is 3-63 lowercase letters, digits or dashes, not starting or ending with a dash.");
        }
        if (g_cdn_ui_mutant != "remote-bucket") remote.s3.bucket = *text;
        return {};
    }
    if (field == "remote.account_id") {
        std::string account = trimmed_lower(*text);
        if (!account.empty() && !is_lower_hex(account, 32)) return refuse("The Account ID is the 32-character code on your R2 overview page.");
        remote.account_id = std::move(account);
        return {};
    }
    if (field == "remote.jurisdiction") {
        if (!is_jurisdiction(*text)) return refuse("is default, eu or fedramp.");
        remote.jurisdiction = *text;
        return {};
    }
    if (field == "remote.public_url") {
        if (text->empty()) return remote.public_url.clear(), Status{};
        if (!valid_public_url(*text)) return refuse("The public URL must be https://... with no name, password, ?, # or space in it.");
        std::string url = with_slash(*text);
        // The shortest channel is one character: anything longer than this can never be a players' base URL.
        if (url.size() + with_slash(remote.s3.prefix).size() + 2 > kCdnPlayerBaseUrlMax) {
            return refuse("is too long: the players' maps.base_url (public URL, prefix and channel) must be at most 200 characters.");
        }
        remote.public_url = std::move(url);
        return {};
    }
    if (field == "remote.prefix") {
        if (g_cdn_ui_mutant != "remote-prefix") remote.s3.prefix = *text;
        return {};
    }
    return refuse("is not a setting of the web host.");
}

std::optional<int> days_until_expiry(std::string_view expires, std::chrono::system_clock::time_point now) {
    const std::optional<std::chrono::system_clock::time_point> at = parse_expires(expires);
    if (!at) return std::nullopt;
    return static_cast<int>(std::chrono::floor<std::chrono::days>(*at - now).count());
}

std::string cdn_expiry_line(std::string_view expires, std::chrono::system_clock::time_point now, bool hosted) {
    const std::optional<int> days = days_until_expiry(expires, now);
    if (!days) return {};
    const std::string what = hosted ? "Hosted channel expires " : "The folder's channel expires ";
    const std::string when = *days >= 0 ? "(in " + std::to_string(*days) + " days)" : "(expired " + std::to_string(-*days) + " days ago)";
    return what + std::string(expires.substr(0, 10)) + " " + when;
}

std::optional<Diagnostic> cdn_expiry_warning(std::string_view expires, std::chrono::system_clock::time_point now, bool hosted) {
    const std::optional<int> days = days_until_expiry(expires, now);
    const int threshold = g_cdn_ui_mutant == "expiry-warn" ? -100000 : kCdnExpiryWarnDays;
    if (!days || *days > threshold) return std::nullopt;
    return warning("PUBLISH.REMOTE_EXPIRING", cdn_expiry_line(expires, now, hosted) + ". Players will stop loading script maps when the channel expires; press Refresh before " +
                                                  std::string(expires.substr(0, 10)) + ".");
}

std::string folder_manifest_expires(const CdnPublishSettings& settings) {
    if (settings.bucket_dir.empty()) return {};
    std::unique_ptr<publish::BlobStore> folder = publish::dir_store(channel_folder(settings));
    Result<std::optional<publish::StoredObject>> object = folder ? folder->get("v1/maps/manifest.signed") : Result<std::optional<publish::StoredObject>>(std::nullopt);
    if (!object.has_value() || !object.value()) return {};
    const std::string_view text(reinterpret_cast<const char*>(object.value()->bytes.data()), object.value()->bytes.size());
    constexpr std::string_view kKey = "\"expires\":\"";
    const std::size_t at = text.find(kKey);
    if (at == std::string_view::npos || at + kKey.size() + 20 > text.size()) return {};
    return std::string(text.substr(at + kKey.size(), 20));
}

std::optional<Diagnostic> cdn_folder_drive_warning(const fs::path& bucket_dir) {
    if (bucket_dir.empty() || g_cdn_ui_mutant == "remote-drive") return std::nullopt;
    std::error_code ec;
    const fs::path absolute = fs::absolute(bucket_dir, ec);
    if (ec) return std::nullopt;
    std::wstring root = absolute.root_path().wstring();
    if (!root.empty() && root.back() != L'\\') root += L'\\';
    CdnDriveFacts facts;
    if (g_cdn_drive_hook) {
        facts = g_cdn_drive_hook(root);
    } else {
        facts.drive_type = GetDriveTypeW(root.c_str());
        wchar_t filesystem[MAX_PATH + 1]{};
        if (GetVolumeInformationW(root.c_str(), nullptr, 0, nullptr, nullptr, nullptr, filesystem, MAX_PATH + 1)) facts.filesystem = filesystem;
    }
    if (facts.drive_type != DRIVE_REMOTE && (facts.filesystem == L"NTFS" || facts.filesystem == L"ReFS")) return std::nullopt;
    return warning(kCdnRemoteDrive,
                   "This folder is on a network or synced drive; if a tool uploads it automatically, players can see the list of maps before its "
                   "pieces. Use Upload it to a web host instead.",
                   echo::path_utf8(bucket_dir));
}

std::string_view cdn_credentials_name(publish::CredSource source) {
    switch (source) {
        case publish::CredSource::Environment: return "environment";
        case publish::CredSource::CredentialManager: return "credential manager";
        case publish::CredSource::None: break;
    }
    return "none";
}

fs::path ec_publish_beside_editor() {
    std::wstring exe(MAX_PATH, L'\0');
    for (;;) {
        const DWORD n = GetModuleFileNameW(nullptr, exe.data(), static_cast<DWORD>(exe.size()));
        if (n == 0) return {};
        if (n < exe.size()) {
            exe.resize(n);
            break;
        }
        exe.resize(exe.size() * 2);
    }
    const fs::path      tool = fs::path(exe).parent_path() / L"ec_publish.exe";
    std::error_code     ec;
    return fs::is_regular_file(tool, ec) ? tool : fs::path{};
}

// ── Signing keys (Rev 3a R3.9) ──────────────────────────────────────────────────────────────────

std::string cdn_key_name(const publish::KeyRecord& key) {
    if (!key.label.empty()) return key.label;
    u64 number_key = 0;
    std::memcpy(&number_key, key.id.data(), sizeof number_key);
    return unnamed_signing_key(number_key);
}

std::string cdn_key_text(const publish::KeyRecord& key) {
    const std::string fingerprint = fingerprint_text(key_fingerprint(key));
    if (perf::mutant("ux2-key-unnamed")) return fingerprint;
    return cdn_key_name(key) + " (" + fingerprint + ")";
}

std::string cdn_key_text(const CdnPublishSettings& settings, const std::array<u8, 8>& id) {
    const auto found = std::find_if(settings.keys.begin(), settings.keys.end(), [&](const publish::KeyRecord& k) { return k.id == id; });
    return found == settings.keys.end() ? std::string("a signing key this PC has no record of") : cdn_key_text(*found);
}

std::string cdn_signing_state_name(publish::ResolvedSigning::State state) {
    switch (state) {
        case publish::ResolvedSigning::State::Signer: return "signer";
        case publish::ResolvedSigning::State::PublicOnly: return "public_only";
        case publish::ResolvedSigning::State::Waiting: break;
    }
    return "waiting";
}

CdnSigning cdn_signing(const CdnPublishSettings& settings) {
    publish::SigningView view{settings.keys, settings.channels, settings.key_file, settings.settings_root};
    if (g_cdn_ui_mutant == "floor-relative") view.settings_root = settings.settings_root.relative_path();
    const publish::ResolvedSigning resolved = publish::resolve_signing_key(view, settings.channel);
    CdnSigning out;
    out.state = resolved.state;
    if (resolved.key) out.key = *resolved.key;
    out.rotate_from = resolved.rotate_from;
    out.floor_file = resolved.floor_file;
    out.findings = resolved.findings;
    return out;
}

fs::path cdn_staging_folder(const CdnPublishSettings& settings) {
    if (!settings.settings_root.is_absolute() || !is_valid_channel_name(settings.channel)) return {};
    return settings.settings_root / L"publish_staging" / echo::path_from_utf8(settings.channel);
}

bool cdn_staged(const CdnPublishSettings& settings) {
    const fs::path staging = cdn_staging_folder(settings);
    std::error_code ec;
    return !staging.empty() && fs::is_regular_file(staging / publish::kStagingPublicKeyFile, ec);
}

std::optional<foundation::HexKey> new_staging_owner() {
    std::array<u8, 16> bytes{};
    if (BCryptGenRandom(nullptr, bytes.data(), static_cast<ULONG>(bytes.size()), BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0) return std::nullopt;
    return foundation::HexKey::bytes(bytes);
}

std::vector<fs::path> cdn_protected_folders(const CdnPublishSettings& settings, const fs::path& project_dir) {
    std::vector<fs::path> folders;
    for (const fs::path& folder : {settings.bucket_dir, project_dir}) {
        if (!folder.empty()) folders.push_back(folder);
    }
    if (settings.settings_root.is_absolute()) folders.push_back(settings.settings_root / L"cdn_publish");
    return folders;
}

std::optional<Diagnostic> bucket_folder_blocker(const CdnPublishSettings& settings, const fs::path& bucket_dir) {
    if (bucket_dir.empty() || !settings.settings_root.is_absolute()) return std::nullopt;
    if (!folders_overlap(bucket_dir, settings.settings_root / L"publish_staging")) return std::nullopt;
    return blocking(kCdnNoStaging, "The folder " + echo::path_utf8(bucket_dir) +
                                       " holds or lies in the editor's folders for prepared maps, which it rebuilds and deletes itself. Choose "
                                       "another folder.");
}

namespace {

// Why `staging` may not be deleted, or nullopt. Every check runs before anything is removed (audit F2).
std::optional<Diagnostic> staging_delete_blocker(const CdnPublishSettings& settings, const fs::path& staging, const fs::path& project_dir,
                                                 std::vector<fs::path>* files, std::vector<fs::path>* folders) {
    const auto refuse = [&](std::string why) {
        return blocking(kCdnNoStaging, "The folder for prepared maps " + echo::path_utf8(staging) + " was not deleted: " + why);
    };
    if (staging.empty() || !settings.staging_owner) return refuse("the editor has no record of making it.");
    if (is_reparse_point(staging)) return refuse("it is a link or junction, which the editor never makes.");
    if (g_cdn_ui_mutant != "staging-no-owner") {
        const fs::path  mark = staging / kStagingOwnerFile;
        std::ifstream   in(mark, std::ios::binary);
        std::string     owner;
        std::getline(in, owner);
        if (is_reparse_point(mark) || !settings.staging_owner->spells(owner)) return refuse("it does not carry the mark of a folder this editor made.");
    }
    const fs::path staging_root = settings.settings_root / L"publish_staging";
    if (!settings.settings_root.is_absolute() || !folders_overlap(staging, staging_root, false)) {
        return refuse("it is not inside " + echo::path_utf8(staging_root) + ".");
    }
    for (const fs::path& folder : cdn_protected_folders(settings, project_dir)) {
        if (folders_overlap(staging, folder, g_cdn_ui_mutant != "staging-one-way")) {
            return refuse("it holds or lies in " + echo::path_utf8(folder) + ", which the editor never deletes.");
        }
    }
    std::vector<fs::path> pending{staging};
    while (!pending.empty()) {
        const fs::path folder = std::move(pending.back());
        pending.pop_back();
        std::error_code ec;
        for (fs::directory_iterator it(folder, ec), end; !ec && it != end; it.increment(ec)) {
            const fs::path path = it->path();
            const DWORD    attributes = GetFileAttributesW(path.c_str());
            if (attributes == INVALID_FILE_ATTRIBUTES) return refuse("the editor could not read " + echo::path_utf8(path) + ".");
            if ((attributes & FILE_ATTRIBUTE_REPARSE_POINT) && g_cdn_ui_mutant != "staging-follow-links") {
                return refuse("it holds the link or junction " + echo::path_utf8(path) + ", which the editor never makes.");
            }
            if (attributes & FILE_ATTRIBUTE_DIRECTORY) {
                folders->push_back(path);
                pending.push_back(path);
            } else {
                files->push_back(path);
            }
        }
        if (ec) return refuse("the editor could not list " + echo::path_utf8(folder) + ".");
    }
    return std::nullopt;
}

std::optional<std::array<u8, 8>> key_id_from_text(std::string_view text) {
    const std::optional<Fingerprint> fingerprint = fingerprint_from_text(text);
    if (!fingerprint) return std::nullopt;
    return fingerprint->bytes();
}

publish::KeyRecord& key_record(std::vector<publish::KeyRecord>& keys, const std::array<u8, 8>& id) {
    const auto found = std::find_if(keys.begin(), keys.end(), [&](const publish::KeyRecord& k) { return k.id == id; });
    if (found != keys.end()) return *found;
    // A record missing its store line is public-only: it can never sign.
    return keys.emplace_back(publish::KeyRecord{id, {}, publish::KeyRecord::Store::Public, {}, publish::KeyRecord::Class::Own});
}

publish::ChannelRecord& channel_record(std::vector<publish::ChannelRecord>& channels, std::string_view name) {
    const auto found = std::find_if(channels.begin(), channels.end(), [&](const publish::ChannelRecord& c) { return c.name == name; });
    if (found != channels.end()) return *found;
    return channels.emplace_back(publish::ChannelRecord{std::string(name), std::nullopt, std::nullopt, false});
}

// key.<16 hex>.public|store|class|label
void load_key_line(std::vector<publish::KeyRecord>& keys, std::string_view rest, const std::string& value) {
    const std::size_t dot = rest.find('.');
    const std::optional<std::array<u8, 8>> id = dot == std::string_view::npos ? std::nullopt : key_id_from_text(rest.substr(0, dot));
    if (!id) return;
    const std::string_view field = rest.substr(dot + 1);
    using Store = publish::KeyRecord::Store;
    using Class = publish::KeyRecord::Class;
    if (field == "public" && value.find_first_of("\r\n") == std::string::npos) {
        key_record(keys, *id).public_line = value;
    } else if (field == "store") {
        publish::KeyRecord& k = key_record(keys, *id);
        if (value == "credman") k.store = Store::Credman;
        else if (value == "public") k.store = Store::Public;
        else if (value.starts_with("file:") && value.size() > 5) k.store = Store::File, k.file = echo::path_from_utf8(value.substr(5));
    } else if (field == "class") {
        publish::KeyRecord& k = key_record(keys, *id);
        k.cls = value == "official" ? Class::Official : value == "test" ? Class::Test : Class::Own;
    } else if (field == "label") {
        key_record(keys, *id).label = value;
    }
}

// channel.<name>.key|previous|players; a channel name may hold dots, the field never does.
void load_channel_line(std::vector<publish::ChannelRecord>& channels, std::string_view rest, const std::string& value) {
    const std::size_t dot = rest.rfind('.');
    if (dot == std::string_view::npos || !is_valid_channel_name(rest.substr(0, dot))) return;
    const std::string_view field = rest.substr(dot + 1);
    if (field == "key" || field == "previous") {
        if (const std::optional<std::array<u8, 8>> id = key_id_from_text(value)) {
            publish::ChannelRecord& c = channel_record(channels, rest.substr(0, dot));
            (field == "key" ? c.key : c.previous) = *id;
        }
    } else if (field == "players") {
        channel_record(channels, rest.substr(0, dot)).players = value == "1";
    }
}

std::string key_store_text(const publish::KeyRecord& k) {
    switch (k.store) {
        case publish::KeyRecord::Store::Credman: return "credman";
        case publish::KeyRecord::Store::File: return "file:" + echo::path_utf8(k.file);
        case publish::KeyRecord::Store::Public: break;
    }
    return "public";
}

std::string key_class_text(publish::KeyRecord::Class cls) {
    return cls == publish::KeyRecord::Class::Official ? "official" : cls == publish::KeyRecord::Class::Test ? "test" : "own";
}

std::optional<publish::KeyRecord> file_key_record(const fs::path& key_file) {
    Result<publish::SigningKey> key = publish::load_key(key_file);
    if (!key.has_value()) return std::nullopt;
    publish::KeyRecord record{key.value().key_id, publish::public_key_line(key.value()), publish::KeyRecord::Store::File, key_file,
                              publish::KeyRecord::Class::Own};
    wipe(key.value());
    return record;
}

bool is_file_signer(const CdnSigning& signing) {
    return signing.state == publish::ResolvedSigning::State::Signer && (!signing.key || signing.key->store == publish::KeyRecord::Store::File);
}

fs::path signer_file(const CdnSigning& signing, const CdnPublishSettings& settings) { return signing.key ? signing.key->file : settings.key_file; }

// Publish, revoke and refresh only (R3.9.7): the one place a signing seed leaves the Credential Manager.
Result<publish::SigningKey> load_signer(const CdnSigning& signing, const CdnPublishSettings& settings) {
    if (signing.state != publish::ResolvedSigning::State::Signer) {
        return std::vector{blocking(kCdnNoSigningKey, "No key on this PC signs the channel " + settings.channel + ". Stage the map instead.")};
    }
    if (is_file_signer(signing)) return publish::load_key(signer_file(signing, settings));
    Result<publish::SecretString> seed = publish::load_signing_key(signing.key->id);
    if (!seed.has_value()) return diagnostics_of(seed);
    return publish::signing_key_from_seed(signing.key->id, seed.value());
}

// The public half every verify uses (R3.9.3): the record's line, or a file key's own; Waiting has none.
Result<std::string> signing_public_line(const CdnSigning& signing, const CdnPublishSettings& settings) {
    if (signing.state == publish::ResolvedSigning::State::Waiting) {
        return std::vector{blocking(kCdnNoPublicKey, "No key signs the channel " + settings.channel +
                                                         " yet, so there is nothing to check or upload it against. Stage the map, and use "
                                                         "Upload pieces until the signing key arrives.")};
    }
    if (!is_file_signer(signing)) return signing.key->public_line;
    Result<publish::SigningKey> key = publish::load_key(signer_file(signing, settings));
    if (!key.has_value()) return diagnostics_of(key);
    std::string line = publish::public_key_line(key.value());
    wipe(key.value());
    return line;
}

Result<std::string> staging_public_line(const fs::path& staging) {
    std::ifstream in(staging / publish::kStagingPublicKeyFile);
    std::string   line, last;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (!line.empty() && !line.starts_with("untrusted comment:")) last = line;
    }
    if (staging.empty() || last.empty()) return std::vector{blocking(kCdnNoStaging, "Nothing is prepared for this channel. Prepare the map first.")};
    return last;
}

// Why Publish, revoke or refresh cannot sign now. Reads a key file (as today) but never the Credential Manager.
std::vector<Diagnostic> signing_refusals(const CdnSigning& signing, const CdnPublishSettings& settings, const fs::path& project_dir) {
    using State = publish::ResolvedSigning::State;
    std::vector<Diagnostic> out;
    if (signing.state == State::Waiting && g_cdn_ui_mutant != "waiting-publishes") {
        out.push_back(blocking(kCdnNoSigningKey, "Waiting for the signing key: no key signs the channel " + settings.channel +
                                                     " yet. Stage the map now; publish when the key arrives (Choose key... or Make a new key... "
                                                     "for a key of your own)."));
    } else if (signing.state == State::PublicOnly) {
        out.push_back(blocking(kCdnNoSigningKey, "The channel " + settings.channel +
                                                     " is signed by its key holder; this PC has only the public key. Stage the map, or have the "
                                                     "key holder sign the folder and use Upload again."));
    }
    for (const Diagnostic& d : signing.findings) {
        if (d.severity != Severity::Blocking) continue;
        if (d.code == "PUBLISH.KEY_NOT_OFFICIAL" && g_cdn_ui_mutant == "players-guard") continue;
        out.push_back(d);
    }
    if (is_file_signer(signing)) {
        const fs::path  file = signer_file(signing, settings);
        std::error_code ec;
        if (!fs::is_regular_file(file, ec)) {
            out.push_back(blocking(kCdnNoKey, "The key file " + echo::path_utf8(file) + " is gone. Choose it again, or make a new key."));
        } else if (Result<publish::SigningKey> key = publish::load_key(file); !key.has_value()) {
            for (const Diagnostic& d : key.diagnostics()) out.push_back(d);
        } else {
            wipe(key.value());
        }
        if (std::optional<Diagnostic> place = key_place_blocker(file, settings.bucket_dir, project_dir)) out.push_back(std::move(*place));
    }
    if (g_cdn_ui_mutant == "sign-draw-read" && signing.key && signing.key->store == publish::KeyRecord::Store::Credman) {
        static_cast<void>(publish::load_signing_key(signing.key->id));
    }
    return out;
}

// The staging folder follows the key's place rule: never in the bucket folder, the project or a git tree.
std::optional<Diagnostic> staging_place_blocker(const CdnPublishSettings& settings, const fs::path& project_dir) {
    const fs::path staging = cdn_staging_folder(settings);
    if (staging.empty()) return blocking(kCdnNoStaging, "The editor has no settings folder to stage in, or the channel name is not valid.");
    const auto inside = [&](std::string where) {
        return blocking(kCdnNoStaging, "The folder for prepared maps " + echo::path_utf8(staging) + " would " + where + ", so it is not used.");
    };
    const bool both_ways = g_cdn_ui_mutant != "staging-one-way";
    if (!settings.bucket_dir.empty() && folders_overlap(staging, settings.bucket_dir, both_ways)) return inside("hold or lie in the folder on this PC where the files are made");
    if (!project_dir.empty() && folders_overlap(staging, project_dir, both_ways)) return inside("hold or lie in the open project's folder");
    if (publish::git_work_tree_of(staging)) return inside("lie in a git work tree");
    return std::nullopt;
}

Status players_guard(const CdnPublishSettings& settings, publish::KeyRecord::Class cls) {
    if (!cdn_channel_players(settings) || cls == publish::KeyRecord::Class::Official || g_cdn_ui_mutant == "players-guard") return {};
    return Status({blocking("PUBLISH.KEY_NOT_OFFICIAL", "The channel " + settings.channel +
                                                            " is the players' channel; only the official key signs it, so this key was not bound.")});
}

fs::path key_floor_file(const CdnPublishSettings& settings, const publish::KeyRecord& key) {
    return key.store == publish::KeyRecord::Store::File ? publish::default_floor_file(key.file, settings.channel)
                                                         : publish::credman_floor_file(settings.settings_root, key.id, settings.channel);
}

// Every check, then `store` (the secret's CredWriteW, when there is one), then the records: a refusal stores nothing.
// The channel's floor moves to the new key (R3.9.5), so it never signs on top of a manifest older than the last one.
Status bind_signing_key(CdnPublishSettings& settings, publish::KeyRecord record, const std::function<Status()>& store = {}) {
    if (Status refused = players_guard(settings, record.cls); !refused.ok()) return refused;
    const auto bound = std::find_if(settings.channels.begin(), settings.channels.end(),
                                    [&](const publish::ChannelRecord& c) { return c.name == settings.channel; });
    std::optional<std::array<u8, 8>>  signed_by = bound != settings.channels.end() ? bound->key : std::nullopt;
    std::optional<publish::KeyRecord> legacy;
    std::vector<fs::path>             floors{publish::credman_floor_file(settings.settings_root, record.id, settings.channel)};
    if (signed_by) {
        const auto signer = std::find_if(settings.keys.begin(), settings.keys.end(), [&](const publish::KeyRecord& k) { return k.id == *signed_by; });
        if (signer != settings.keys.end()) floors.push_back(key_floor_file(settings, *signer));
    } else if (!settings.key_file.empty()) {
        floors.push_back(publish::default_floor_file(settings.key_file, settings.channel));
        // Until now the legacy key_file signed this channel: record it, so the next publish rotates from it.
        if (settings.key_file != record.file && (legacy = file_key_record(settings.key_file))) signed_by = legacy->id;
    }
    const fs::path target = key_floor_file(settings, record);
    if (target.is_absolute() && g_cdn_ui_mutant != "change-floor-reset") {
        for (const fs::path& floor : floors) {
            if (!floor.is_absolute()) continue;
            if (Status carried = publish::carry_floor(floor, target, settings.channel); !carried.ok()) return carried;
        }
    }
    if (store) {
        if (Status stored = store(); !stored.ok()) return stored;
    }
    if (legacy) key_record(settings.keys, legacy->id) = std::move(*legacy);
    const std::array<u8, 8> id = record.id;
    settings.key_file = record.store == publish::KeyRecord::Store::File ? record.file : settings.key_file;
    key_record(settings.keys, id) = std::move(record);
    publish::ChannelRecord& channel = channel_record(settings.channels, settings.channel);
    if (signed_by && *signed_by != id) channel.previous = *signed_by;
    channel.key = id;
    return {};
}

// R3.9.2: an ec_publish seed's floors beside it (<file>.<channel>.floor) go to the Credential Manager key's place.
Status copy_seed_floors(const CdnPublishSettings& settings, const fs::path& seed_file, const std::array<u8, 8>& key_id) {
    if (seed_file.empty() || !settings.settings_root.is_absolute() || g_cdn_ui_mutant == "seed-floor-skip") return {};
    const std::wstring prefix = seed_file.filename().wstring() + L".", suffix = L".floor";
    std::error_code    ec;
    for (fs::directory_iterator it(seed_file.parent_path(), ec), end; !ec && it != end; it.increment(ec)) {
        const std::wstring name = it->path().filename().wstring();
        if (name.size() <= prefix.size() + suffix.size() || !name.starts_with(prefix) || !name.ends_with(suffix)) continue;
        const std::string channel = echo::path_utf8(name.substr(prefix.size(), name.size() - prefix.size() - suffix.size()));
        if (!is_valid_channel_name(channel)) continue;
        if (Status carried = publish::carry_floor(it->path(), publish::credman_floor_file(settings.settings_root, key_id, channel), channel); !carried.ok()) {
            return carried;
        }
    }
    return {};
}

std::string json_text(std::string_view text) {
    std::string out = "\"";
    for (const char c : text) {
        if (c == '"' || c == '\\') out += '\\', out += c;
        else if (static_cast<u8>(c) < 0x20) out += ' ';
        else out += c;
    }
    return out + "\"";
}

}  // namespace

Status bind_signing_key_file(CdnPublishSettings& settings, const fs::path& key_file) {
    Result<publish::SigningKey> key = publish::load_key(key_file);
    if (!key.has_value()) return Status(diagnostics_of(key));
    wipe(key.value());
    std::optional<publish::KeyRecord> record = file_key_record(key_file);
    if (!record) return Status({blocking(kCdnNoKey, "The key file " + echo::path_utf8(key_file) + " could not be read.")});
    return bind_signing_key(settings, std::move(*record));
}

Status remove_staging_folder(const CdnPublishSettings& settings, const fs::path& project_dir) {
    const fs::path  staging = cdn_staging_folder(settings);
    std::error_code ec;
    if (!staging.empty() && fs::symlink_status(staging, ec).type() == fs::file_type::not_found) return {};
    std::vector<fs::path> files, folders;
    if (std::optional<Diagnostic> refused = staging_delete_blocker(settings, staging, project_dir, &files, &folders)) return Status({*refused});
    // Files, then folders deepest first, then the mark and the folder itself: a stop part way leaves the mark, so it can be retried.
    const fs::path mark = staging / kStagingOwnerFile;
    bool           removed = true;
    for (const fs::path& file : files) {
        if (file == mark) continue;
        SetFileAttributesW(file.c_str(), FILE_ATTRIBUTE_NORMAL);
        removed = DeleteFileW(file.c_str()) && removed;
    }
    for (auto it = folders.rbegin(); it != folders.rend(); ++it) removed = RemoveDirectoryW(it->c_str()) && removed;
    if (removed) removed = DeleteFileW(mark.c_str()) && RemoveDirectoryW(staging.c_str());
    if (!removed) return Status({blocking(kCdnNoStaging, "Part of the folder for prepared maps " + echo::path_utf8(staging) + " could not be deleted.")});
    return {};
}

Status prepare_staging_folder(const CdnPublishSettings& settings, const fs::path& project_dir, bool rebuild) {
    const fs::path  staging = cdn_staging_folder(settings);
    std::error_code ec;
    if (staging.empty()) return Status({blocking(kCdnNoStaging, "The editor has no settings folder to stage in, or the channel name is not valid.")});
    if (!settings.staging_owner) return Status({blocking(kCdnNoStaging, "The editor isn't ready to publish yet. Open Export > Online again.")});
    const bool exists = fs::symlink_status(staging, ec).type() != fs::file_type::not_found;
    if (exists && !rebuild) return {};
    if (exists) {
        if (Status removed = remove_staging_folder(settings, project_dir); !removed.ok()) return removed;
    }
    fs::create_directories(staging, ec);
    const auto refused = [&] { return Status({blocking(kCdnNoStaging, "The editor could not make the folder for prepared maps " + echo::path_utf8(staging) + ".")}); };
    if (ec) return refused();
    foundation::AtomicTextFile mark(staging / kStagingOwnerFile);
    mark.out() << *settings.staging_owner << '\n';
    if (!mark.commit().ok()) return refused();
    return {};
}

namespace {

// The name typed at import, on one line; empty keeps the name a re-imported key already has.
std::string key_label(const CdnPublishSettings& settings, const std::array<u8, 8>& id, std::string_view typed) {
    std::string label;
    for (const char c : typed) label += c == '\r' || c == '\n' ? ' ' : c;
    const std::size_t first = label.find_first_not_of(' ');
    label = first == std::string::npos ? std::string{} : label.substr(first, label.find_last_not_of(' ') - first + 1);
    if (!label.empty()) return label;
    const auto found = std::find_if(settings.keys.begin(), settings.keys.end(), [&](const publish::KeyRecord& k) { return k.id == id; });
    return found == settings.keys.end() ? std::string{} : found->label;
}

}  // namespace

Status import_signing_key(CdnPublishSettings& settings, std::span<const u8> file_bytes, const publish::SecretString* password, bool official,
                          const fs::path& source_file, std::string_view label) {
    const publish::KeyRecord::Class cls = official ? publish::KeyRecord::Class::Official : publish::KeyRecord::Class::Own;
    if (Status refused = players_guard(settings, cls); !refused.ok()) return refused;
    Result<publish::ImportedKey> imported = publish::import_key_bytes(file_bytes, password);
    if (!imported.has_value()) return Status(diagnostics_of(imported));
    publish::ImportedKey& key = imported.value();
    publish::KeyRecord    record{key.key_id, key.public_line, publish::KeyRecord::Store::Public, {}, cls};
    record.label = key_label(settings, key.key_id, label);
    if (!key.seed) return bind_signing_key(settings, std::move(record));
    if (publish::detect_key_form(file_bytes) == publish::KeyForm::EcSeed) {
        if (Status floors = copy_seed_floors(settings, source_file, key.key_id); !floors.ok()) return floors;
    }
    record.store = publish::KeyRecord::Store::Credman;
    if (g_cdn_ui_mutant == "signkey-to-ini") {
        const std::string_view seed = key.seed->view();
        record.public_line += ' ' + foundation::planted_text("signkey-to-ini", {.bytes = std::span(reinterpret_cast<const u8*>(seed.data()), seed.size())});
    }
    return bind_signing_key(settings, std::move(record), [&] { return publish::save_signing_key(key.key_id, *key.seed); });
}

Status choose_signing_key(CdnPublishSettings& settings, const fs::path& key_file, const publish::SecretString* password) {
    Result<publish::SecretString> bytes = publish::read_secret_file(key_file, 4096);
    if (!bytes.has_value()) return Status(diagnostics_of(bytes));
    if (publish::detect_key_form(bytes.value().bytes()) == publish::KeyForm::EcSeed || g_cdn_ui_mutant == "choose-seed-only") {
        return bind_signing_key_file(settings, key_file);
    }
    return import_signing_key(settings, bytes.value().bytes(), password, false, key_file);
}

std::optional<std::array<u8, 8>> cdn_key_id_from_text(std::string_view text) { return key_id_from_text(text); }

Status change_cdn_signing_key(CdnPublishSettings& settings, const std::array<u8, 8>& key_id) {
    const auto found = std::find_if(settings.keys.begin(), settings.keys.end(), [&](const publish::KeyRecord& k) { return k.id == key_id; });
    if (found == settings.keys.end()) {
        return Status({blocking(kCdnNoKey, "This PC has no record of that signing key. Import it first.")});
    }
    return bind_signing_key(settings, *found);
}

Status forget_cdn_signing_key(CdnPublishSettings& settings, const std::array<u8, 8>& key_id) {
    const auto found = std::find_if(settings.keys.begin(), settings.keys.end(), [&](const publish::KeyRecord& k) { return k.id == key_id; });
    if (found == settings.keys.end()) return Status({blocking(kCdnNoKey, "This PC has no record of that signing key.")});
    const std::string id = cdn_key_text(*found);
    if (found->store == publish::KeyRecord::Store::File) {
        return Status({blocking(kCdnNoKey, "Signing key " + id + " is the file " + echo::path_utf8(found->file) +
                                               ", and the editor never deletes files. Choose another key in Change signing key...; the file is yours to "
                                               "keep or delete.")});
    }
    if (found->store == publish::KeyRecord::Store::Public) {
        return Status({blocking(kCdnNoKey, "Only the public half of signing key " + id + " is on this PC; there is nothing to forget.")});
    }
    if (Status removed = publish::forget_signing_key(key_id); !removed.ok()) return removed;
    found->store = publish::KeyRecord::Store::Public;
    if (g_cdn_ui_mutant == "forget-deletes-floor" && settings.settings_root.is_absolute()) {
        // Floor files are keyed by the key id's file spelling (credman_floor_file), never by the shown key text.
        const fs::path    floors      = publish::credman_floor_file(settings.settings_root, key_id, "any").parent_path();
        const std::string file_prefix = publish::hex_of(key_id) + ".";
        std::error_code   ec;
        for (fs::directory_iterator it(floors, ec), end; !ec && it != end; it.increment(ec))
            if (echo::path_utf8(it->path().filename()).starts_with(file_prefix)) fs::remove(it->path(), ec);
    }
    return {};
}

Result<std::string> make_cdn_test_key(CdnPublishSettings& settings) {
    const publish::KeyRecord::Class cls = g_cdn_ui_mutant == "test-key-official" ? publish::KeyRecord::Class::Official : publish::KeyRecord::Class::Test;
    if (Status refused = players_guard(settings, cls); !refused.ok()) return diagnostics_of(refused);
    std::array<u8, 8>             id{};
    Result<publish::SecretString> seed = publish::SecretString::zeroed(32);
    if (!seed.has_value()) return diagnostics_of(seed);
    if (BCryptGenRandom(nullptr, id.data(), static_cast<ULONG>(id.size()), BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0 ||
        BCryptGenRandom(nullptr, seed.value().bytes().data(), 32, BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0) {
        return std::vector{blocking(kCdnNoKey, "The system random generator failed; no test key was made.")};
    }
    Result<publish::SigningKey> key = publish::signing_key_from_seed(id, seed.value());
    if (!key.has_value()) return diagnostics_of(key);
    std::string line = publish::public_key_line(key.value());
    wipe(key.value());
    if (Status bound = bind_signing_key(settings, publish::KeyRecord{id, line, publish::KeyRecord::Store::Credman, {}, cls},
                                        [&] { return publish::save_signing_key(id, seed.value()); });
        !bound.ok()) {
        return diagnostics_of(bound);
    }
    return line;
}

std::string cdn_signing_json(const CdnPublishSettings& settings) {
    const CdnSigning signing = cdn_signing(settings);
    std::string      store = "key_file";
    if (signing.key) store = signing.key->store == publish::KeyRecord::Store::Credman ? "credential_manager"
                           : signing.key->store == publish::KeyRecord::Store::Public  ? "public_only"
                                                                                      : "file";
    const bool  legacy_signer = !signing.key && signing.state == publish::ResolvedSigning::State::Signer;
    std::string out = ",\"signing\":" + json_text(cdn_signing_state_name(signing.state)) +
                      ",\"signing_key_id\":" + json_text(signing.key ? fingerprint_digits(key_fingerprint(*signing.key)) : std::string{}) +
                      ",\"signing_store\":" + json_text(signing.state == publish::ResolvedSigning::State::Waiting ? std::string("none") : store) +
                      ",\"signing_class\":" + json_text(signing.key ? key_class_text(signing.key->cls) : legacy_signer ? "own" : "") +
                      ",\"signing_public_key\":" + json_text(signing.key ? signing.key->public_line : std::string{}) +
                      ",\"staged\":" + (cdn_staged(settings) ? "true" : "false");
    if (g_cdn_ui_mutant == "agent-reads-key" && signing.key && signing.key->store == publish::KeyRecord::Store::Credman) {
        if (Result<publish::SecretString> seed = publish::load_signing_key(signing.key->id); seed.has_value()) {
            const std::string_view bytes = seed.value().view();
            out += ",\"signing_seed\":\"" + foundation::planted_text("agent-reads-key", {.bytes = std::span(reinterpret_cast<const u8*>(bytes.data()), bytes.size())}) + '"';
        }
    }
    return out;
}

bool cdn_channel_players(const CdnPublishSettings& settings) {
    const auto found = std::find_if(settings.channels.begin(), settings.channels.end(),
                                    [&](const publish::ChannelRecord& c) { return c.name == settings.channel; });
    return found != settings.channels.end() && found->players;
}

void set_cdn_channel_players(CdnPublishSettings& settings, bool players) {
    if (g_cdn_ui_mutant == "players-flag-ignored") return;
    channel_record(settings.channels, settings.channel).players = players;
}

std::string cdn_unmark_players_explanation(std::string_view channel) {
    return "Unmark '" + std::string(channel) + "' as the players' channel? Now only the official key may publish, revoke or refresh it. "
           "Once unmarked, any key may: your own key or a test key could then sign what players download.";
}

bool cdn_players_write_asks(CdnPublishSettings& settings, bool players) {
    if (!players && cdn_channel_players(settings) && g_cdn_ui_mutant != "unmark-without-ask") return true;
    set_cdn_channel_players(settings, players);
    return false;
}

Result<publish::PublishReport> stage_channel(const fs::path& staging, publish::ChannelOptions channel, bool seal,
                                             const std::function<Result<publish::PublishReport>(publish::ChannelOptions&)>& publish_into,
                                             std::string* staging_line_out) {
    channel.key = publish::ephemeral_signing_key();
    channel.floor_file.clear();
    channel.rotate_from.reset();
    const std::string staging_line = publish::public_key_line(channel.key);
    if (staging_line_out) *staging_line_out = staging_line;
    Result<publish::PublishReport> report = publish::init_channel(channel);
    if (report.has_value()) report = publish_into(channel);
    wipe(channel.key);
    if (!report.has_value() || !seal || g_cdn_ui_mutant == "skip-seal") return report;
    if (Status sealed = publish::seal_staging_channel(staging, staging_line); !sealed.ok()) return Result<publish::PublishReport>(diagnostics_of(sealed));
    return report;
}

namespace {

bool has_id(const std::vector<std::string>& ids, std::string_view id) { return std::find(ids.begin(), ids.end(), id) != ids.end(); }

constexpr std::size_t kGuildNameMax = 64;

std::string_view trimmed(std::string_view text) {
    const std::size_t first = text.find_first_not_of(" \t");
    if (first == std::string_view::npos) return {};
    return text.substr(first, text.find_last_not_of(" \t") - first + 1);
}

bool is_valid_guild_name(std::string_view name) {
    return name.size() <= kGuildNameMax && name.find('=') == std::string_view::npos &&
           std::none_of(name.begin(), name.end(), [](char c) { return static_cast<unsigned char>(c) < 0x20; });
}

// One entry: an id, with the name typed after it if any. A repeated id keeps its first entry.
Status add_guild_entry(std::string_view id_text, std::optional<std::string_view> name, std::vector<std::string>& ids, CdnGuildNames& names) {
    if (trimmed(id_text).empty() && !name) return {};
    const std::optional<std::string> id = publish::normalize_guild_id(id_text);
    if (!id) {
        return Status({blocking(kCdnGuild, "'" + std::string(trimmed(id_text)) + "' is not a lobby group's id. Type it as nEVR logs it "
                                           "(session group requested group=...), up to 64 letters, digits or -, then = and its name if you "
                                           "want one: 5b2b7c3e-... = Echo Lounge.", std::string(trimmed(id_text)))});
    }
    if (name && !is_valid_guild_name(*name)) {
        return Status({blocking(kCdnGuild, "The name of guild " + *id + " is over " + std::to_string(kGuildNameMax) + " characters, or holds = or "
                                           "a control character. A name runs to the end of its line, so put each named guild on a line of "
                                           "its own.", *id)});
    }
    if (has_id(ids, *id)) return {};
    ids.push_back(*id);
    if (name && !name->empty()) names[*id] = std::string(*name);
    return {};
}

// The Guild ids field: one entry per line, an id or "id = name". A name runs to the end of its line, commas included, so a
// name is never read as more ids; ids before the = may share the line, separated by commas, and the last one takes the
// name. A space inside an id does not split it: "Echo Lounge" typed without an id is refused, not read as two ids.
Status parse_guild_ids(std::string_view text, std::vector<std::string>& guilds, CdnGuildNames& names) {
    std::vector<std::string> parsed;
    CdnGuildNames parsed_names;
    for (std::size_t at = 0; at < text.size();) {
        const std::size_t end = std::min(text.find_first_of("\r\n", at), text.size());
        const std::string_view line = text.substr(at, end - at);
        at = end + 1;
        const std::size_t eq = line.find('=');
        const std::string_view ids = line.substr(0, eq);
        const std::optional<std::string_view> name =
            eq == std::string_view::npos ? std::nullopt : std::optional<std::string_view>(trimmed(line.substr(eq + 1)));
        for (std::size_t from = 0; from <= ids.size();) {
            const std::size_t comma = std::min(ids.find(',', from), ids.size());
            const bool last = comma == ids.size();
            if (Status s = add_guild_entry(ids.substr(from, comma - from), last ? name : std::nullopt, parsed, parsed_names); !s.ok()) return s;
            from = comma + 1;
        }
    }
    guilds = std::move(parsed);
    names = std::move(parsed_names);
    return {};
}

// An ini guilds= or guilds.removed= value: ids separated by commas; a removed one may carry "@<serial>" (removed_over).
// Names live on guild.name.<id>= lines. An "id=name" entry from before that is still read: those names never held a comma.
Status parse_guild_ini_line(std::string_view value, std::vector<std::string>& guilds, CdnGuildNames& names,
                            std::map<std::string, u64, std::less<>>* over) {
    std::vector<std::string> parsed;
    CdnGuildNames parsed_names;
    std::map<std::string, u64, std::less<>> parsed_over;
    for (std::size_t at = 0; at <= value.size();) {
        const std::size_t comma = std::min(value.find(',', at), value.size());
        const std::string_view entry = value.substr(at, comma - at);
        at = comma + 1;
        const std::size_t eq = entry.find('=');
        std::string_view id_text = entry.substr(0, eq);
        const std::optional<std::string_view> name =
            eq == std::string_view::npos ? std::nullopt : std::optional<std::string_view>(trimmed(entry.substr(eq + 1)));
        std::optional<u64> serial;
        if (const std::size_t sign = id_text.find('@'); sign != std::string_view::npos) {
            const std::string_view digits = trimmed(id_text.substr(sign + 1));
            u64 read = 0;
            const auto [end, error] = std::from_chars(digits.data(), digits.data() + digits.size(), read);
            if (!over || digits.empty() || error != std::errc() || end != digits.data() + digits.size()) {
                return Status({blocking(kCdnGuild, "'" + std::string(trimmed(entry)) + "' is not a guild id.", std::string(trimmed(entry)))});
            }
            serial = read;
            id_text = id_text.substr(0, sign);
        }
        if (Status s = add_guild_entry(id_text, name, parsed, parsed_names); !s.ok()) return s;
        if (serial) parsed_over[*publish::normalize_guild_id(id_text)] = *serial;
    }
    guilds = std::move(parsed);
    names = std::move(parsed_names);
    if (over) *over = std::move(parsed_over);
    return {};
}

std::string joined_ids(const std::vector<std::string>& ids, const std::map<std::string, u64, std::less<>>& over) {
    std::string text;
    for (const std::string& id : ids) {
        if (!text.empty()) text += ",";
        text += id;
        if (const auto serial = over.find(id); serial != over.end()) text += "@" + std::to_string(serial->second);
    }
    return text;
}

// The serial of the channel folder's copy of `guild` while that copy lists it.
std::optional<u64> folder_listing_serial(const CdnPublishSettings& settings, const std::string& guild) {
    if (settings.bucket_dir.empty() || !publish::is_valid_channel(settings.channel)) return std::nullopt;
    const std::unique_ptr<publish::BlobStore> folder = publish::dir_store(channel_folder(settings));
    if (!folder) return std::nullopt;
    const auto object = folder->get(publish::guild_manifest_key(guild));
    if (!object.ok() || !object.value()) return std::nullopt;
    return publish::listed_guild_serial(object.value()->bytes, guild);
}

// A spent removal leaves only the folder's removed copy, which Revoke, Refresh and Upload still re-sign or send.
bool folder_holds_guilds(const CdnPublishSettings& settings) {
    if (settings.bucket_dir.empty() || !publish::is_valid_channel(settings.channel)) return false;
    const std::unique_ptr<publish::BlobStore> folder = publish::dir_store(channel_folder(settings));
    if (!folder) return false;
    const auto found = folder->guild_ids();
    return found.ok() && !found.value().empty();
}

std::string joined_entries(const std::vector<std::string>& ids, const CdnGuildNames& names, std::string_view separator,
                           std::string_view equals) {
    std::string text;
    for (const std::string& id : ids) {
        if (!text.empty()) text += separator;
        text += id;
        if (const auto name = names.find(id); name != names.end()) text += std::string(equals) + name->second;
    }
    return text;
}

}  // namespace

Status export_cdn_upload_script(const CdnPublishSettings& settings, const fs::path& script, const fs::path& ec_publish) {
    if (script.empty()) return Status({blocking(kCdnRemoteField, "Choose where to save the upload script.")});
    if (ec_publish.empty()) return Status({blocking(kCdnRemoteField, "ec_publish.exe is not beside the editor, so the script would have nothing to run.")});
    if (!settings.bucket_dir.empty() && is_inside(script, settings.bucket_dir) && g_cdn_ui_mutant != "export-script") {
        return Status({blocking(kCdnRemoteField, "Save the script outside the folder on this PC that is uploaded.", echo::path_utf8(script))});
    }
    if (!remote_target_configured(settings.remote)) return Status({blocking(kCdnNotConfigured, "Set up publishing first.")});
    if (std::optional<Diagnostic> no_guild = guild_blocker(settings, true)) return Status({std::move(*no_guild)});
    const publish::S3Settings s3 = resolve_remote_target(settings.remote);
    if (Status valid = publish::validate(s3); !valid.ok()) return valid;
    Result<std::string> public_line = signing_public_line(cdn_signing(settings), settings);
    if (!public_line.has_value()) return Status(diagnostics_of(public_line));
    const std::string public_key = public_line.value();

    fs::path pub = script;
    pub.replace_extension(L".pub");
    const std::string pub_text = "untrusted comment: Echo CDN public key for the channel " + settings.channel + "\n" + public_key + "\n";
    std::string text = "# Uploads the channel folder '" + settings.channel + "' to the web host: the pieces first, the manifest last.\r\n"
                       "# It holds no secret. Credentials: ECHO_CDN_ACCESS_KEY_ID + ECHO_CDN_SECRET_ACCESS_KEY, or Publish > Set credentials... in the editor.\r\n"
                       "# Extra arguments pass through, such as -- --dry-run or --deep.\r\n"
                       "$ErrorActionPreference = 'Stop'\r\n& " +
                       powershell_quoted(echo::path_utf8(ec_publish)) + " upload --bucket " + powershell_quoted(echo::path_utf8(channel_folder(settings))) +
                       " --pub-key " + powershell_quoted(echo::path_utf8(pub)) + " --channel " + powershell_quoted(settings.channel) + " --endpoint " +
                       powershell_quoted(s3.endpoint) + " --region " + powershell_quoted(s3.region) + " --remote-bucket " + powershell_quoted(s3.bucket) +
                       (s3.prefix.empty() ? std::string() : " --prefix " + powershell_quoted(s3.prefix)) + " --addressing " +
                       std::string(kCdnAddressingNames[static_cast<std::size_t>(s3.addressing)]) + " --parallel " + std::to_string(settings.remote.parallel) +
                       " @args\r\nexit $LASTEXITCODE\r\n";
    if (Status wrote = fs_bytes::write_all_bytes(pub, std::span(reinterpret_cast<const u8*>(pub_text.data()), pub_text.size())); !wrote.ok()) return wrote;
    return fs_bytes::write_all_bytes(script, std::span(reinterpret_cast<const u8*>(text.data()), text.size()));
}

// ── Settings ─────────────────────────────────────────────────────────────────────────────────────

CdnPublishSettings load_cdn_publish_settings(const fs::path& ini) {
    CdnPublishSettings settings;
    std::ifstream      in(ini);
    std::string        line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        const std::size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        const std::string key = line.substr(0, eq), value = line.substr(eq + 1);
        if (key == "bucket_dir") settings.bucket_dir = echo::path_from_utf8(value);
        else if (key == "channel" && is_valid_channel_name(value)) settings.channel = value;
        else if (key == "key_file") settings.key_file = echo::path_from_utf8(value);
        else if (key == "quest") settings.quest = value == "1";
        else if (key == "expires_days") {
            unsigned days = 0;
            const auto [end, ec] = std::from_chars(value.data(), value.data() + value.size(), days);
            if (ec == std::errc{} && end == value.data() + value.size() && days >= 1 && days <= 3650) settings.expires_days = days;
        } else if (key.starts_with("published.") && compare_versions(value, value)) {
            settings.published.emplace_back(key.substr(10), value);
        } else if (key.starts_with("remote.") && !is_cdn_credential_field(key)) {
            static_cast<void>(set_cdn_remote_field(settings.remote, key, ini_field_value(key, value)));
        } else if (key.starts_with("key.")) {
            load_key_line(settings.keys, std::string_view(key).substr(4), value);
        } else if (key.starts_with("channel.")) {
            load_channel_line(settings.channels, std::string_view(key).substr(8), value);
        } else if (key == "signing.official_trust" && (value == "compiled" || value == "configured" || value == "unknown")) {
            settings.official_trust = value;
        } else if (key == "staging.owner") {
            settings.staging_owner = staging_owner_of(value);
        } else if (key == "guilds" || key == "guilds.removed") {
            const bool removed = key == "guilds.removed";
            CdnGuildNames names;
            // A damaged line is kept as it was and blocks every signing action until it is fixed, so no id is lost.
            if (parse_guild_ini_line(value, removed ? settings.removed_guilds : settings.guilds, names, removed ? &settings.removed_over : nullptr).ok()) {
                settings.guild_names.merge(names);
            } else if (g_cdn_ui_mutant != "guild-ini-drop") {
                (removed ? settings.damaged_removed_line : settings.damaged_guilds_line) = value;
            }
        } else if (key.starts_with("guild.name.")) {
            const std::optional<std::string> id = publish::normalize_guild_id(std::string_view(key).substr(11));
            if (id && !value.empty() && is_valid_guild_name(value)) settings.guild_names[*id] = value;
        }
    }
    std::erase_if(settings.removed_guilds, [&](const std::string& id) { return has_id(settings.guilds, id); });
    std::erase_if(settings.removed_over, [&](const auto& entry) { return !has_id(settings.removed_guilds, entry.first); });
    std::erase_if(settings.keys, [](const publish::KeyRecord& k) { return k.public_line.empty(); });
    settings.settings_root = ini.parent_path();
    migrate_r2_endpoint(settings.remote);
    return settings;
}

namespace {

CdnFolderState setting_or_none(const fs::path& setting, bool valid) {
    return {setting, setting.empty() ? CdnFolderSource::None : CdnFolderSource::Setting, valid};
}

}  // namespace

std::string_view cdn_folder_source_name(CdnFolderSource source) {
    switch (source) {
        case CdnFolderSource::Setting: return "setting";
        case CdnFolderSource::Detected: return "auto-detected";
        case CdnFolderSource::Environment: return "env var";
        case CdnFolderSource::None: break;
    }
    return "none";
}

std::string cdn_folder_line(const CdnFolderState& state) {
    if (state.folder.empty()) return "(not found)";
    const std::string line = echo::path_utf8(state.folder) + " (" + std::string(cdn_folder_source_name(state.source));
    return line + (state.valid ? ")" : ", not valid)");
}

CdnPublishSources cdn_publish_sources(const CdnPublishSettings& settings, const fs::path& quest_data, const fs::path& pc_corpus,
                                      const GameDiscovery& game) {
    std::error_code   ec;
    CdnPublishSources sources;
    sources.quest_files = setting_or_none(quest_data, quest::quest_packages_root(quest_data).has_value());
    if (game.folder) {
        sources.game = {*game.folder, game.source == GameSource::Saved ? CdnFolderSource::Setting : CdnFolderSource::Detected, true};
    }
    // StockIndex::load's own preconditions, checked without reading the game's data
    sources.pc_stock = setting_or_none(pc_corpus, sources.game.valid && !pc_corpus.empty() && fs::is_directory(pc_corpus, ec));
    const CdnSigning signing = cdn_signing(settings);
    sources.key_present = signing.state == publish::ResolvedSigning::State::Signer &&
                          (!is_file_signer(signing) || fs::is_regular_file(signer_file(signing, settings), ec));
    return sources;
}

Status save_cdn_publish_settings(const CdnPublishSettings& settings, const fs::path& ini) {
    std::string text = "bucket_dir=" + echo::path_utf8(settings.bucket_dir) + "\nchannel=" + settings.channel + "\nkey_file=" +
                       echo::path_utf8(settings.key_file) + "\nquest=" + (settings.quest ? "1" : "0") +
                       "\nexpires_days=" + std::to_string(settings.expires_days) + "\n";
    for (const auto& [key, version] : settings.published) text += "published." + key + "=" + version + "\n";
    for (const std::string_view field : kCdnRemoteFields) {
        if (g_cdn_ui_mutant == "remote-endpoint" && field == "remote.endpoint") continue;
        text += std::string(field) + "=" + ini_text(cdn_remote_field(settings.remote, field)) + "\n";
    }
    for (const publish::KeyRecord& k : settings.keys) {
        const std::string id = fingerprint_digits(key_fingerprint(k));
        text += "key." + id + ".public=" + k.public_line + "\nkey." + id + ".store=" + key_store_text(k) + "\nkey." + id + ".class=" +
                key_class_text(k.cls) + "\n";
        if (!k.label.empty()) text += "key." + id + ".label=" + k.label + "\n";
    }
    for (const publish::ChannelRecord& c : settings.channels) {
        if (const std::optional<Fingerprint> key = channel_key_fingerprint(c)) text += "channel." + c.name + ".key=" + fingerprint_digits(*key) + "\n";
        if (const std::optional<Fingerprint> previous = channel_previous_fingerprint(c))
            text += "channel." + c.name + ".previous=" + fingerprint_digits(*previous) + "\n";
        text += "channel." + c.name + ".players=" + (c.players ? "1" : "0") + "\n";
    }
    text += "signing.official_trust=" + settings.official_trust + "\n";
    std::string tail = "guilds=" + (settings.damaged_guilds_line.empty() ? joined_ids(settings.guilds, {}) : settings.damaged_guilds_line) + "\n";
    if (!settings.damaged_removed_line.empty()) tail += "guilds.removed=" + settings.damaged_removed_line + "\n";
    else if (!settings.removed_guilds.empty()) tail += "guilds.removed=" + joined_ids(settings.removed_guilds, settings.removed_over) + "\n";
    for (const auto& [id, name] : settings.guild_names) {
        if (has_id(settings.guilds, id) || has_id(settings.removed_guilds, id)) tail += "guild.name." + id + "=" + name + "\n";
    }
    std::error_code ec;
    fs::create_directories(ini.parent_path(), ec);
    foundation::AtomicTextFile file(ini);
    file.out() << text;
    if (settings.staging_owner) file.out() << "staging.owner=" << *settings.staging_owner << '\n';
    file.out() << tail;
    if (!file.commit().ok()) return Status({blocking(kCdnNoBucket, "The editor could not save the Publish settings to " + echo::path_utf8(ini) + ".")});
    return {};
}

// nevr's channel rule; the name is also a folder, and Windows drops a trailing dot.
bool is_valid_channel_name(std::string_view name) { return publish::is_valid_channel(name) && name.back() != '.'; }

Status set_cdn_guilds(CdnPublishSettings& settings, std::string_view text) {
    std::vector<std::string> guilds;
    CdnGuildNames names;
    if (Status parsed = parse_guild_ids(text, guilds, names); !parsed.ok()) return parsed;
    for (const std::string& old : settings.guilds) {
        if (has_id(guilds, old) || has_id(settings.removed_guilds, old)) continue;
        settings.removed_guilds.push_back(old);
        settings.removed_over.erase(old);
        if (const std::optional<u64> listed = folder_listing_serial(settings, old)) settings.removed_over[old] = *listed;
    }
    std::erase_if(settings.removed_guilds, [&](const std::string& id) { return has_id(guilds, id); });
    std::erase_if(settings.removed_over, [&](const auto& entry) { return !has_id(settings.removed_guilds, entry.first); });
    std::erase_if(settings.guild_names, [&](const auto& entry) { return !has_id(settings.removed_guilds, entry.first); });
    settings.guild_names.merge(names);
    settings.guilds = std::move(guilds);
    settings.damaged_guilds_line.clear();
    settings.damaged_removed_line.clear();   // the bucket folder still records each removed guild's copy (ChannelOptions)
    return {};
}

std::string cdn_guilds_text(const CdnPublishSettings& settings, std::string_view separator) {
    if (!settings.damaged_guilds_line.empty()) return settings.damaged_guilds_line;
    return joined_entries(settings.guilds, settings.guild_names, separator, " = ");
}
std::string cdn_removed_guilds_text(const CdnPublishSettings& settings, std::string_view separator) {
    return joined_entries(settings.removed_guilds, settings.guild_names, separator, " = ");
}
std::string cdn_guild_label(const CdnPublishSettings& settings, const std::string& id) {
    const auto name = settings.guild_names.find(id);
    return name == settings.guild_names.end() ? id : name->second;
}

std::optional<Diagnostic> guild_blocker(const CdnPublishSettings& settings, bool removed_suffice) {
    if (!settings.damaged_guilds_line.empty() || !settings.damaged_removed_line.empty()) {
        const bool listed = !settings.damaged_guilds_line.empty();
        return blocking(kCdnGuild, listed ? "The saved Guild ids could not be read back: '" + settings.damaged_guilds_line + "'. Fix them in "
                                            "Guild ids; nothing is published, revoked, refreshed or uploaded until then."
                                          : "The saved list of removed guilds could not be read back: '" + settings.damaged_removed_line +
                                            "'. Retype Guild ids to clear it; the folder on this PC still holds each removed guild's copy, "
                                            "and every publish re-signs those.");
    }
    if (!settings.guilds.empty()) return std::nullopt;
    if (removed_suffice && (!settings.removed_guilds.empty() || folder_holds_guilds(settings))) return std::nullopt;
    return blocking(kCdnNoGuild, "Add the guild id of the lobby group whose players get these maps (Guild ids). nEVR v6.18.1 finds a channel "
                                 "only through a lobby group's list of maps.");
}

std::optional<int> compare_versions(std::string_view a, std::string_view b) {
    std::optional<std::vector<unsigned long>> x = version_fields(a), y = version_fields(b);
    if (!x || !y) return std::nullopt;
    const std::size_t n = std::max(x->size(), y->size());
    x->resize(n, 0);
    y->resize(n, 0);
    return *x < *y ? -1 : *x == *y ? 0 : 1;
}

std::string next_cdn_version(std::string_view last) {
    std::optional<std::vector<unsigned long>> fields = version_fields(last);
    if (!fields) return "1";
    ++fields->back();
    std::string out;
    for (std::size_t i = 0; i < fields->size(); ++i) out += (i ? "." : "") + std::to_string((*fields)[i]);
    return out;
}

fs::path channel_folder(const CdnPublishSettings& settings) { return settings.bucket_dir / echo::path_from_utf8(settings.channel); }

std::string last_published(const CdnPublishSettings& settings, std::string_view map_id) {
    const std::string key = published_key(settings.channel, map_id);
    for (const auto& [k, version] : settings.published) {
        if (k == key) return version;
    }
    return {};
}

std::optional<Diagnostic> key_place_blocker(const fs::path& key_file, const fs::path& bucket_dir, const fs::path& project_dir) {
    if (key_file.empty() || perf::mutant("cdn-key-anywhere")) return std::nullopt;
    const auto refused = [&](std::string where) {
        return blocking(kCdnKeyPlace, "The signing key " + echo::path_utf8(key_file) + " is " + where +
                                          ". Anyone holding it can publish maps as you. Keep it in a private folder of its own, outside the "
                                          "folder that is uploaded, the project and any git folder, then choose it again (or make a new key there).");
    };
    if (!bucket_dir.empty() && dist::may_lie_within(bucket_dir, key_file)) {
        return refused("inside " + echo::path_utf8(bucket_dir) + ", which is uploaded as a whole");
    }
    if (!project_dir.empty() && dist::may_lie_within(project_dir, key_file)) {
        return refused("inside the project folder " + echo::path_utf8(project_dir) + ", which is shared with the project");
    }
    if (const std::optional<fs::path> repo = publish::git_work_tree_of(key_file)) {
        return refused("inside the git work tree " + echo::path_utf8(*repo) + ", where a commit would publish it");
    }
    return std::nullopt;
}

namespace {

std::vector<Diagnostic> publish_or_stage_blockers(const CdnPublishSettings& settings, std::string_view map_id, std::string_view version,
                                                  const fs::path& project_dir, bool stage) {
    std::vector<Diagnostic> out;
    if (!nevrmap::is_valid_map_id(map_id)) {
        out.push_back(blocking(kCdnMapName,
                               "'" + std::string(map_id) + "' can't be the id of an online map. Rename the map in Map settings > General: a lowercase letter, then up to 54 "
                               "lowercase letters, digits or _.",
                               std::string(map_id)));
    }
    std::error_code ec;
    if (settings.bucket_dir.empty() || !fs::is_directory(settings.bucket_dir, ec)) {
        out.push_back(blocking(kCdnNoBucket, settings.bucket_dir.empty()
                                                 ? "Choose the folder on this PC, under Where it is kept."
                                                 : "The folder " + echo::path_utf8(settings.bucket_dir) + " isn't there any more. Choose another one."));
    }
    if (!is_valid_channel_name(settings.channel)) {
        out.push_back(blocking(kCdnChannel, "A channel name is 1-32 lowercase letters, digits, - or _, starting with a letter or digit."));
    }
    if (!compare_versions(version, version)) {
        out.push_back(blocking(kCdnVersion, "The version is dotted numbers, such as 1 or 1.2.0."));
    } else if (const std::string last = last_published(settings, map_id); !last.empty() && compare_versions(version, last).value_or(1) <= 0) {
        out.push_back(blocking(kCdnVersionNotNewer, "This PC already published " + last + " of '" + std::string(map_id) + "' to " + settings.channel +
                                                        ". Use " + next_cdn_version(last) + " or higher."));
    }
    if (stage) {
        if (std::optional<Diagnostic> place = staging_place_blocker(settings, project_dir)) {
            out.push_back(std::move(*place));
        }
    } else {
        if (std::optional<Diagnostic> no_guild = guild_blocker(settings)) out.push_back(std::move(*no_guild));
        std::vector<Diagnostic> refused = signing_refusals(cdn_signing(settings), settings, project_dir);
        out.insert(out.end(), std::make_move_iterator(refused.begin()), std::make_move_iterator(refused.end()));
    }
    return out;
}

}  // namespace

std::vector<Diagnostic> cdn_publish_blockers(const CdnPublishSettings& settings, std::string_view map_id, std::string_view version,
                                             const fs::path& project_dir) {
    return publish_or_stage_blockers(settings, map_id, version, project_dir, false);
}

std::vector<Diagnostic> cdn_stage_blockers(const CdnPublishSettings& settings, std::string_view map_id, std::string_view version,
                                           const fs::path& project_dir) {
    return publish_or_stage_blockers(settings, map_id, version, project_dir, true);
}

// ── A run ────────────────────────────────────────────────────────────────────────────────────────

CdnRun::CdnRun(std::string map_id, std::string version, std::string channel, bool revoke) {
    view_.map_id = std::move(map_id);
    view_.version = std::move(version);
    view_.channel = std::move(channel);
    view_.revoke = revoke;
    view_.doing = revoke ? "Starting the revoke..." : "Exporting the map...";
}

CdnRunView CdnRun::view() const {
    const std::lock_guard lock(mutex_);
    return view_;
}
bool CdnRun::done() const {
    const std::lock_guard lock(mutex_);
    return view_.done;
}
u64 CdnRun::revision() const {
    const std::lock_guard lock(mutex_);
    return revision_;
}
void CdnRun::step(std::string doing) {
    const std::lock_guard lock(mutex_);
    ++revision_;
    view_.doing = std::move(doing);
}
void CdnRun::found(std::span<const Diagnostic> findings) {
    const std::lock_guard lock(mutex_);
    ++revision_;
    view_.findings.insert(view_.findings.end(), findings.begin(), findings.end());
}
void CdnRun::uploaded(std::string key, u64 bytes) {
    const std::lock_guard lock(mutex_);
    ++revision_;
    view_.uploaded.push_back({std::move(key), bytes});
    view_.uploaded_bytes += bytes;
}
void CdnRun::already_there() {
    const std::lock_guard lock(mutex_);
    ++revision_;
    ++view_.already_there;
}
void CdnRun::finish(bool ok, std::optional<u64> serial) {
    const std::lock_guard lock(mutex_);
    if (view_.done) return;
    ++revision_;
    view_.done = true;
    view_.ok = ok;
    view_.serial = serial;
    if (!ok) view_.doing = view_.revoke ? "Revoke refused" : "Publish refused";
    else if (view_.revoke) view_.doing = serial ? "Revoked" : "Already revoked";
    else if (view_.map_id.empty() && serial) view_.doing = "Refreshed the channel (serial " + std::to_string(*serial) + ")";
    else view_.doing = serial ? "Published" : "Nothing changed: this version is already in the channel";
    if (view_.dry_run) {
        view_.doing = "Dry run: " + std::string(!ok ? "the publish would be refused" : serial ? "would sign serial " + std::to_string(*serial) : "nothing would change") +
                      "; nothing was written." + (view_.remote_line.empty() ? std::string() : " " + view_.remote_line);
        return;
    }
    if (!view_.remote_uploaded) return;
    const std::string serial_text = serial ? " (serial " + std::to_string(*serial) + ")" : std::string();
    if (view_.map_id.empty() && !serial) {
        view_.doing = view_.remote_line;   // Upload again, Check hosted bucket, Test connection
    } else if (!*view_.remote_uploaded && view_.revoke) {
        view_.ok = false;
        view_.doing = "Revoked in the folder" + serial_text + ", but NOT yet on the web host: " + view_.remote_line + " Press Upload again.";
    } else if (!*view_.remote_uploaded) {
        view_.doing = (view_.map_id.empty() ? "Refreshed the folder" : "Published to the folder") + serial_text + ". The upload didn't finish: " + view_.remote_line +
                      " Players still see the previous version, so nothing is broken.";
    } else {
        view_.doing += ". " + view_.remote_line;
    }
}

void CdnRun::cancel() {
    publish::RemoteStore* remote = nullptr;
    {
        const std::lock_guard lock(mutex_);
        if (g_cdn_ui_mutant == "stop-upload") return;
        cancel_requested_ = true;
        ++revision_;
        remote = remote_;
        // Closing the handles under the lock keeps the store alive: attach_remote(nullptr) waits for it.
        if (remote) remote->abort_in_flight();
    }
}
bool CdnRun::cancel_requested() const {
    const std::lock_guard lock(mutex_);
    return cancel_requested_;
}
void CdnRun::attach_remote(publish::RemoteStore* remote) {
    const std::lock_guard lock(mutex_);
    remote_ = remote;
    if (remote_ && cancel_requested_) remote_->abort_in_flight();
}
void CdnRun::set_dry_run(bool dry_run) {
    const std::lock_guard lock(mutex_);
    ++revision_;
    view_.dry_run = dry_run;
}

void CdnRun::upload_progress(const publish::UploadProgress& p) {
    std::string phase;
    switch (p.phase) {
        case publish::UploadPhase::Checking:
        case publish::UploadPhase::Listing: phase = "Checking the web host"; break;
        case publish::UploadPhase::Uploading:
            phase = "Uploading " + std::to_string(p.blobs_done) + " of " + std::to_string(p.blobs_total) + " pieces (" + std::to_string(p.bytes_sent / (1024 * 1024)) +
                    " of " + std::to_string(p.bytes_total / (1024 * 1024)) + " MB)";
            break;
        case publish::UploadPhase::Confirming: phase = "Confirming"; break;
        case publish::UploadPhase::Manifest: phase = "Writing the list of maps last"; break;
        case publish::UploadPhase::Done: phase = "Done"; break;
    }
    const std::lock_guard lock(mutex_);
    ++revision_;
    view_.upload_phase = phase;
    view_.doing = std::move(phase);
    view_.upload_blobs_total = p.blobs_total;
    view_.upload_blobs_done = p.blobs_done;
    view_.upload_bytes_total = p.bytes_total;
    view_.upload_bytes_sent = p.bytes_sent;
}

void CdnRun::upload_result(bool uploaded, std::string remote_line, const publish::UploadReport* report) {
    const std::lock_guard lock(mutex_);
    ++revision_;
    view_.remote_uploaded = uploaded;
    view_.remote_line = std::move(remote_line);
    if (!report) return;
    view_.hosted_expires = report->hosted_expires;
    view_.damaged = report->damaged;
    view_.unverified = report->unverified;
    view_.conditional_writes = report->conditional_writes;
    view_.hosted_serial = report->manifest_written ? std::optional<u64>(report->local_serial) : report->remote_serial_before;
}

namespace {

std::string upload_line(const publish::UploadReport& r, bool deep, bool plan_only) {
    if (deep) {
        std::string line = "Checked " + std::to_string(r.blobs_in_manifest) + " pieces on the web host: " + std::to_string(r.damaged) + " damaged or missing";
        if (r.unverified > 0) line += ", " + std::to_string(r.unverified) + " couldn't be checked (not counted as fine)";
        else if (r.damaged == 0 && r.to_upload == 0) line = "Checked " + std::to_string(r.blobs_in_manifest) + " pieces on the web host: no damage";
        if (plan_only && (r.damaged > 0 || r.to_upload > 0)) line += ". Upload again repairs it";
        return line + ".";
    }
    if (plan_only) {
        return "Would upload " + std::to_string(r.to_upload) + " pieces (" + megabytes(r.uploaded_bytes) + "); " + std::to_string(r.already_there) +
               " already there; the list of maps goes last.";
    }
    if (r.remote_was_current && r.uploaded == 0) return "The web host was already up to date.";
    return "Uploaded " + std::to_string(r.uploaded) + " pieces (" + megabytes(r.uploaded_bytes) + ") to the web host; " + std::to_string(r.already_there) +
           " were already there; the list of maps went last.";
}

struct UploadHow {
    bool                   deep{}, plan_only{};
    publish::UploadSource* source{};   // the dry run's overlay; null: the channel folder
    bool                   staging{};  // Upload pieces: the staging folder, blobs only, verified with staging.pub
};

Status upload_tail(const CdnPublishSettings& settings, CdnRun& run, const UploadHow& how, const std::function<bool()>& cancelled) {
    const auto fail = [&run](std::vector<Diagnostic> why) {
        run.found(why);
        run.upload_result(false, why.empty() ? std::string("the upload stopped.") : why.front().message, nullptr);
        return Status(std::move(why));
    };
    if (!settings.remote.enabled) return fail({blocking(kCdnRemoteField, "Turn on Upload it to a web host first.")});
    if (!remote_target_configured(settings.remote)) return fail({blocking(kCdnNotConfigured, "Set up publishing first.")});
    if (!how.staging) {
        if (std::optional<Diagnostic> no_guild = guild_blocker(settings, true)) return fail({std::move(*no_guild)});
    }
    const publish::S3Settings target = resolve_remote_target(settings.remote);
    const fs::path      staging = how.staging ? cdn_staging_folder(settings) : fs::path{};
    Result<std::string> public_key = how.staging ? staging_public_line(staging) : signing_public_line(cdn_signing(settings), settings);
    if (!public_key.has_value()) return fail(diagnostics_of(public_key));
    Result<std::pair<publish::S3Credentials, publish::CredSource>> credentials = publish::find_credentials(target);
    if (!credentials.has_value()) return fail(diagnostics_of(credentials));
    if (credentials.value().second == publish::CredSource::Environment) {
        const Diagnostic residual = info("PUBLISH.REMOTE_ENV", "credentials come from environment variables; crash dumps may contain them");
        run.found(std::span(&residual, 1));
    }
    run.step("Checking the web host");
    Result<std::unique_ptr<publish::RemoteStore>> remote = publish::s3_remote(target, settings.channel, std::move(credentials.value().first));
    if (!remote.has_value()) return fail(diagnostics_of(remote));
    std::unique_ptr<publish::UploadSource> folder = how.source ? nullptr : publish::folder_source(how.staging ? staging : channel_folder(settings));
    publish::UploadSource*                 source = how.source ? how.source : folder.get();
    if (!source) return fail({blocking("PUBLISH.REMOTE_LOCAL_BAD", "The channel folder can't be read; publish once first.")});

    publish::UploadOptions options;
    options.remote = remote.value().get();
    options.source = source;
    options.channel = settings.channel;
    options.public_key_line = public_key.value();
    if (!how.staging) {
        options.guilds = settings.guilds;
        options.removed_guilds = settings.removed_guilds;
    }
    options.blobs_only = how.staging;
    options.parallel = settings.remote.parallel;
    options.plan_only = how.plan_only;
    options.deep = how.deep;
    options.progress = [&run](const publish::UploadProgress& p) { run.upload_progress(p); };
    options.cancelled = [&run, &cancelled] { return run.cancel_requested() || (cancelled && cancelled()); };
    run.attach_remote(remote.value().get());
    Result<publish::UploadReport> report = publish::upload_channel(options);
    run.attach_remote(nullptr);

    std::vector<Diagnostic> findings = diagnostics_of(report);
    if (!report.has_value()) {
        run.found(findings);
        const auto first = std::find_if(findings.begin(), findings.end(), [](const Diagnostic& d) { return d.severity == Severity::Blocking; });
        run.upload_result(false, first != findings.end() ? first->message : std::string("the upload stopped."), nullptr);
        return Status(std::move(findings));
    }
    const publish::UploadReport& r = report.value();
    if (r.body_checks && !r.body_checks->content_md5 && !r.body_checks->checksum_sha256 && !has_code(findings, "PUBLISH.REMOTE_NO_CHECKSUM")) {
        findings.push_back(warning("PUBLISH.REMOTE_NO_CHECKSUM", "This host doesn't check the bytes it receives, so pieces were checked by size only. Run Check the "
                                                                 "uploaded files after uploading."));
    }
    if (r.conditional_writes == false && !has_code(findings, "PUBLISH.REMOTE_NO_CAS")) {
        findings.push_back(warning("PUBLISH.REMOTE_NO_CAS", "This host can't stop two computers uploading at once; upload from one computer."));
    }
    if (std::optional<Diagnostic> expiring = cdn_expiry_warning(r.hosted_expires, std::chrono::system_clock::now(), true)) {
        if (!has_code(findings, expiring->code)) findings.push_back(std::move(*expiring));
    }
    run.found(findings);
    std::string line = upload_line(r, how.deep, how.plan_only);
    if (const std::string expiry = cdn_expiry_line(r.hosted_expires, std::chrono::system_clock::now(), true); !expiry.empty()) line += " " + expiry + ".";
    run.upload_result(true, std::move(line), &r);
    return Status(std::move(findings));
}

}  // namespace

Status run_cdn_upload(const CdnPublishSettings& settings, CdnRun& run, bool deep, bool plan_only, const std::function<bool()>& cancelled) {
    return upload_tail(settings, run, UploadHow{deep, plan_only, nullptr}, cancelled);
}

Status run_cdn_publish(const CdnPublishRequest& request, const dist::MapFile& map, const dist::StockIndex& stock,
                       std::span<const nevrmap::StockMark> derived_marks, const fs::path& kfclvl,
                       const QuestPackager& quest,
                       const std::function<bool()>& cancelled) {
    CdnRun&   run = *request.run;
    const auto stop = [&run](std::vector<Diagnostic> why) {
        run.found(why);
        run.finish(false, std::nullopt);
        return Status(std::move(why));
    };
    // Again at run time: the agent path never saw the page, and the key or folder may have changed since the click.
    if (std::vector<Diagnostic> blockers = request.stage ? cdn_stage_blockers(request.settings, map.name, request.version, request.project_dir)
                                                         : cdn_publish_blockers(request.settings, map.name, request.version, request.project_dir);
        !blockers.empty()) {
        return stop(std::move(blockers));
    }

    run.step("Checking against the stock game list...");
    Result<std::unique_ptr<nevrmap::StockFacts>> facts = make_editor_stock_facts(stock, StockFactsUse::Publish);
    if (!facts.has_value()) return stop(diagnostics_of(facts));
    // E2 re-checks every member, block index included, against the same facts the package was written against.
    Result<std::unique_ptr<publish::StockList>> pc_list =
        publish::stock_list_of(static_cast<const nevrmap::IndexStockFacts&>(*facts.value()));
    if (!pc_list.has_value()) return stop(diagnostics_of(pc_list));

    run.step("Writing the PC package...");
    nevrmap::NevrmapOptions options;
    options.platform = nevrmap::kPlatformPc;
    {
        Result<std::vector<u8>> exported = fs_bytes::read_all_bytes(kfclvl);
        if (!exported.has_value()) return stop(diagnostics_of(exported));
        options.source_sha256 = sha256_of(exported.value());
    }
    options.derived_marks.assign(derived_marks.begin(), derived_marks.end());
    const fs::path  packages = request.scratch / L"packages";
    std::error_code ec;
    fs::create_directories(packages, ec);
    Result<fs::path> pc = nevrmap::write_nevrmap(map, *facts.value(), options, packages, packages);
    if (!pc.has_value()) return stop(diagnostics_of(pc));
    run.found(non_blocking(pc.diagnostics()));
    std::vector<fs::path> files{pc.value()};

    std::optional<QuestPackage> quest_package;
    if (request.settings.quest) {
        if (!quest) {
            return stop({blocking(kCdnQuestRefused, "Publishing for Quest needs the Quest export, and this run has none. Choose the Quest data folder "
                                                    "in Settings > Game, or switch the Quest version off. Nothing was uploaded.")});
        }
        run.step("Writing the Quest package (" + map.name + std::string(nevrmap::kQuestLevelSuffix) + ")...");
        Result<QuestPackage> written = quest(QuestPackageInput{map, *facts.value(), derived_marks, options.source_sha256, packages});
        if (!written.has_value()) return stop(diagnostics_of(written));
        run.found(non_blocking(written.diagnostics()));
        run.found(written.value().stand_ins);
        if (!written.value().quest_stock) {
            return stop({blocking(kCdnQuestRefused, "The Quest exporter gave no Quest stock list, so the Quest package cannot be checked. Nothing was uploaded.")});
        }
        files.push_back(written.value().package);
        quest_package = std::move(written.value());
    }
    if (cancelled && cancelled()) return stop({blocking(kCdnStopped, "Stopped before the upload; nothing was uploaded.")});

    const publish::StockList* const quest_stock = quest_package ? quest_package->quest_stock.get() : nullptr;
    if (request.stage) {
        run.step(request.dry_run ? "Preparing the map..." : "Preparing the pieces, signed with a temporary key...");
        const fs::path staging = cdn_staging_folder(request.settings);
        if (Status made = prepare_staging_folder(request.settings, request.project_dir, !request.dry_run); !made.ok()) return stop(diagnostics_of(made));
        std::unique_ptr<publish::BlobStore> folder = publish::dir_store(staging);
        std::unique_ptr<publish::BlobStore> overlay = request.dry_run ? publish::overlay_store(*folder) : nullptr;
        if (request.dry_run) {
            run.set_dry_run(true);
            if (!overlay) return stop({blocking(kCdnStopped, "The dry run can't start in this build (no in-memory store); nothing was written.")});
        }
        RecordingStore          store(overlay ? *overlay : *folder, run);
        publish::ChannelOptions channel;
        channel.store = &store;
        channel.channel = request.settings.channel;
        channel.expires_days = request.settings.expires_days;
        Result<publish::PublishReport> report = stage_channel(staging, std::move(channel), !request.dry_run, [&](publish::ChannelOptions& c) {
            return publish::publish(c, files, *pc_list.value(), quest_stock, request.scratch / L"split");
        });
        static_cast<void>(fs::remove_all(request.scratch / L"split", ec));
        if (!report.has_value()) return stop(diagnostics_of(report));
        run.found(report.diagnostics());
        const Diagnostic staged = info("CDN.PUBLISH.STAGED", request.dry_run ? "Compared with the prepared copy; the real publish will continue the channel's own serial."
                                                                             : "Prepared in " + echo::path_utf8(staging) + ". No channel changed and nothing was "
                                                                               "uploaded: Upload pieces sends the pieces, and the list of maps waits for the signing key.");
        run.found(std::span(&staged, 1));
        run.finish(true, std::nullopt);
        return Status(diagnostics_of(report));
    }
    run.step("Uploading the pieces the web host does not have yet...");
    const CdnSigning signing = cdn_signing(request.settings);
    Result<publish::SigningKey> key = load_signer(signing, request.settings);
    if (!key.has_value()) return stop(diagnostics_of(key));
    std::unique_ptr<publish::BlobStore> folder = publish::dir_store(channel_folder(request.settings));
    // Dry run: E2 writes into memory over the folder, and signs against a scratch copy of the floor.
    std::unique_ptr<publish::BlobStore> overlay;
    if (request.dry_run) {
        run.set_dry_run(true);
        if (g_cdn_ui_mutant != "dry-run") overlay = publish::overlay_store(*folder);
        if (!overlay && g_cdn_ui_mutant != "dry-run") {
            wipe(key.value());
            return stop({blocking(kCdnStopped, "The dry run can't start in this build (no in-memory store); nothing was written.")});
        }
    }
    RecordingStore                      store(overlay ? *overlay : *folder, run);
    publish::ChannelOptions             channel;
    channel.store = &store;
    channel.key = key.value();
    channel.channel = request.settings.channel;
    channel.guilds = request.settings.guilds;
    channel.removed_guilds = request.settings.removed_guilds;
    channel.removed_over = request.settings.removed_over;
    channel.floor_file = signing.floor_file;
    if (g_cdn_ui_mutant != "rotate-drop") channel.rotate_from = signing.rotate_from;
    if (overlay) {
        const fs::path scratch_floor = request.scratch / L"dry_run.floor";
        static_cast<void>(fs::remove(scratch_floor, ec));
        if (fs::exists(channel.floor_file, ec)) fs::copy_file(channel.floor_file, scratch_floor, ec);
        channel.floor_file = scratch_floor;
    }
    channel.expires_days = request.settings.expires_days;
    wipe(key.value());
    const publish::StockList*      quest_list = quest_stock;
    // The first publish to a channel folder creates the channel; afterwards init is a no-op.
    Result<publish::PublishReport> report = publish::init_channel(channel);
    if (report.has_value()) report = publish::publish(channel, files, *pc_list.value(), quest_list, request.scratch / L"split");
    wipe(channel.key);
    static_cast<void>(fs::remove_all(request.scratch / L"split", ec));
    if (!report.has_value()) return stop(diagnostics_of(report));
    run.found(report.diagnostics());
    if (!request.dry_run) {
        cdn_publisher().remember_published(request.settings.channel, map.name, request.version);
        cdn_publisher().forget_removed_guilds(request.settings.removed_guilds);
    }
    std::vector<Diagnostic> all = diagnostics_of(report);
    if (cdn_hosted_on(request.settings.remote)) {
        std::unique_ptr<publish::UploadSource> planned = overlay ? publish::store_source(*overlay, channel_folder(request.settings)) : nullptr;
        if (!overlay || planned) {
            const Status uploaded = upload_tail(request.settings, run, UploadHow{false, request.dry_run, planned.get()}, cancelled);
            all.insert(all.end(), uploaded.diagnostics().begin(), uploaded.diagnostics().end());
        }
    }
    run.finish(true, report.value().manifest_written ? std::optional<u64>(report.value().serial) : std::nullopt);
    return Status(std::move(all));
}

// ── The publisher ────────────────────────────────────────────────────────────────────────────────

CdnPublisher::~CdnPublisher() { shutdown(); }

void CdnPublisher::load(const fs::path& ini) {
    CdnPublishSettings settings = load_cdn_publish_settings(ini);
    const std::lock_guard lock(mutex_);
    ini_ = ini;
    settings_ = std::move(settings);
    ++generation_;
}

fs::path CdnPublisher::settings_file() const {
    const std::lock_guard lock(mutex_);
    return ini_;
}

CdnPublishSettings CdnPublisher::settings() const {
    const std::lock_guard lock(mutex_);
    return settings_;
}

void CdnPublisher::ensure_staging_owner() {
    CdnPublishSettings current = settings();
    if (current.staging_owner) return;
    current.staging_owner = new_staging_owner();
    set_settings(std::move(current));
}

void CdnPublisher::set_settings(CdnPublishSettings settings) {
    fs::path ini;
    {
        const std::lock_guard lock(mutex_);
        settings_ = std::move(settings);
        settings = settings_;
        ini = ini_;
        ++generation_;
    }
    if (!ini.empty()) static_cast<void>(save_cdn_publish_settings(settings, ini));
}

void CdnPublisher::remember_published(std::string_view channel, std::string_view map_id, std::string_view version) {
    CdnPublishSettings current = settings();
    const std::string  key = published_key(channel, map_id);
    const auto         at = std::find_if(current.published.begin(), current.published.end(), [&](const auto& p) { return p.first == key; });
    if (at != current.published.end()) at->second = std::string(version);
    else current.published.emplace_back(key, std::string(version));
    set_settings(std::move(current));
}

void CdnPublisher::forget_removed_guilds(const std::vector<std::string>& signed_removed) {
    if (signed_removed.empty() || g_cdn_ui_mutant == "removed-kept") return;
    CdnPublishSettings current = settings();
    const auto spent = [&](const std::string& id) { return has_id(signed_removed, id); };
    if (std::erase_if(current.removed_guilds, spent) == 0) return;
    std::erase_if(current.removed_over, [&](const auto& entry) { return spent(entry.first); });
    std::erase_if(current.guild_names, [&](const auto& entry) { return spent(entry.first) && !has_id(current.guilds, entry.first); });
    set_settings(std::move(current));
}

std::string CdnPublisher::version() const {
    const std::lock_guard lock(mutex_);
    return version_;
}
void CdnPublisher::set_version(std::string typed) {
    const std::lock_guard lock(mutex_);
    version_ = std::move(typed);
    ++generation_;
}
std::string CdnPublisher::map_id() const {
    const std::lock_guard lock(mutex_);
    return map_id_;
}
void CdnPublisher::set_map_id(std::string id) {
    const std::lock_guard lock(mutex_);
    map_id_ = std::move(id);
}
u64 CdnPublisher::generation() const {
    const std::lock_guard lock(mutex_);
    return generation_;
}

std::shared_ptr<CdnRun> CdnPublisher::begin_publish(std::string id, std::string ver) {
    const std::lock_guard lock(mutex_);
    if (latest_ && !latest_->done()) return nullptr;
    latest_ = std::make_shared<CdnRun>(std::move(id), std::move(ver), settings_.channel, false);
    return latest_;
}

std::shared_ptr<CdnRun> CdnPublisher::latest() const {
    const std::lock_guard lock(mutex_);
    return latest_;
}

bool CdnPublisher::busy() const {
    const std::lock_guard lock(mutex_);
    return latest_ && !latest_->done();
}

Status CdnPublisher::start_task(std::shared_ptr<CdnRun> run, std::function<void(CdnRun&)> task) {
    const std::lock_guard lock(mutex_);
    if (latest_ && !latest_->done()) return Status({blocking(kCdnBusy, "A publish or revoke is still running. Wait for it to finish.")});
    if (worker_.joinable()) worker_.join();   // finished: its run is done
    latest_ = run;
    worker_ = std::thread([run = std::move(run), task = std::move(task)] {
        task(*run);
        run->finish(false, std::nullopt);   // a no-op unless the task forgot to finish
    });
    return {};
}

Status CdnPublisher::start_revoke(std::string id) {
    const CdnPublishSettings current = settings();
    std::vector<Diagnostic>  refused;
    std::error_code          ec;
    if (!nevrmap::is_valid_map_id(id)) refused.push_back(blocking(kCdnMapName, "'" + id + "' is not the id of an online map.", id));
    if (!fs::is_directory(channel_folder(current), ec)) {
        refused.push_back(blocking(kCdnNoBucket, "Nothing was ever published to " + current.channel + " in this folder, so there is nothing to revoke."));
    }
    if (std::optional<Diagnostic> no_guild = guild_blocker(current, true)) refused.push_back(std::move(*no_guild));
    const CdnSigning signing = cdn_signing(current);
    for (Diagnostic& d : signing_refusals(signing, current, {})) refused.push_back(std::move(d));
    if (!refused.empty()) return Status(std::move(refused));
    auto run = std::make_shared<CdnRun>(id, std::string{}, current.channel, true);
    return start_task(std::move(run), [this, current, signing, id](CdnRun& r) {
        r.step("Revoking '" + id + "' in " + current.channel + "...");
        Result<publish::SigningKey> key = load_signer(signing, current);
        if (!key.has_value()) {
            r.found(key.diagnostics());
            return r.finish(false, std::nullopt);
        }
        std::unique_ptr<publish::BlobStore> folder = publish::dir_store(channel_folder(current));
        RecordingStore                      store(*folder, r);
        publish::ChannelOptions             channel;
        channel.store = &store;
        channel.key = key.value();
        channel.channel = current.channel;
        channel.guilds = current.guilds;
        channel.removed_guilds = current.removed_guilds;
        channel.removed_over = current.removed_over;
        channel.floor_file = signing.floor_file;
        if (g_cdn_ui_mutant != "rotate-drop") channel.rotate_from = signing.rotate_from;
        channel.expires_days = current.expires_days;
        wipe(key.value());
        Result<publish::PublishReport> report = publish::revoke(channel, id);
        wipe(channel.key);
        r.found(report.diagnostics());
        if (report.has_value()) forget_removed_guilds(current.removed_guilds);
        if (report.has_value() && cdn_hosted_on(current.remote)) static_cast<void>(run_cdn_upload(current, r, false, false, {}));
        r.finish(report.has_value(), report.has_value() && report.value().manifest_written ? std::optional<u64>(report.value().serial) : std::nullopt);
    });
}

Status CdnPublisher::start_new_key(fs::path out, const fs::path& project_dir) {
    std::error_code ec;
    if (out.empty()) return Status({blocking(kCdnNoKey, "Choose where to save the new key.")});
    if (std::optional<Diagnostic> place = key_place_blocker(out, settings().bucket_dir, project_dir)) return Status({std::move(*place)});
    if (fs::exists(out, ec)) {
        return Status({blocking(kCdnNoKey, echo::path_utf8(out) + " already exists, and a key file is never replaced. Choose a new name.")});
    }
    auto run = std::make_shared<CdnRun>(std::string{}, std::string{}, settings().channel, false);
    return start_task(std::move(run), [this, out](CdnRun& r) {
        r.step("Making a new signing key...");
        Status wrote = publish::write_new_key(out);
        r.found(wrote.diagnostics());
        if (!wrote.ok()) return r.finish(false, std::nullopt);
        CdnPublishSettings current = settings();
        const Status       bound = bind_signing_key_file(current, out);
        r.found(bound.diagnostics());
        if (!bound.ok()) return r.finish(false, std::nullopt);
        set_settings(std::move(current));
        const Diagnostic made{Severity::Info, "CDN.PUBLISH.KEY_MADE",
                              "Made a new signing key. Keep " + echo::path_utf8(out) + " private and backed up; never share or commit it. Players "
                              "trust its public key (shown on this page).",
                              {}, {}};
        r.found(std::span(&made, 1));
        r.finish(true, std::nullopt);
    });
}

Status CdnPublisher::start_upload(bool deep, bool plan_only) {
    const CdnPublishSettings current = settings();
    if (!remote_target_configured(current.remote)) return Status({blocking(kCdnNotConfigured, "Set up publishing first.")});
    if (!current.remote.enabled) return Status({blocking(kCdnRemoteField, "Turn on Upload it to a web host first.")});
    auto run = std::make_shared<CdnRun>(std::string{}, std::string{}, current.channel, false);
    return start_task(std::move(run), [current, deep, plan_only](CdnRun& r) {
        const Status uploaded = run_cdn_upload(current, r, deep, plan_only, {});
        r.finish(uploaded.ok(), std::nullopt);
    });
}

Status CdnPublisher::start_refresh() {
    const CdnPublishSettings current = settings();
    std::error_code          ec;
    if (!fs::is_directory(channel_folder(current), ec)) {
        return Status({blocking(kCdnNoBucket, "Nothing was ever published to " + current.channel + " in this folder, so there is nothing to refresh.")});
    }
    if (std::optional<Diagnostic> no_guild = guild_blocker(current, true)) return Status({std::move(*no_guild)});
    const CdnSigning signing = cdn_signing(current);
    if (std::vector<Diagnostic> refused = signing_refusals(signing, current, {}); !refused.empty()) return Status(std::move(refused));
    auto run = std::make_shared<CdnRun>(std::string{}, std::string{}, current.channel, false);
    return start_task(std::move(run), [this, current, signing](CdnRun& r) {
        r.step("Refreshing the channel (new expiry)...");
        Result<publish::SigningKey> key = load_signer(signing, current);
        if (!key.has_value()) {
            r.found(key.diagnostics());
            return r.finish(false, std::nullopt);
        }
        std::unique_ptr<publish::BlobStore> folder = publish::dir_store(channel_folder(current));
        RecordingStore                      store(*folder, r);
        publish::ChannelOptions             channel;
        channel.store = &store;
        channel.key = key.value();
        channel.channel = current.channel;
        channel.guilds = current.guilds;
        channel.removed_guilds = current.removed_guilds;
        channel.removed_over = current.removed_over;
        channel.floor_file = signing.floor_file;
        if (g_cdn_ui_mutant != "rotate-drop") channel.rotate_from = signing.rotate_from;
        channel.expires_days = current.expires_days;
        wipe(key.value());
        Result<publish::PublishReport> report = g_cdn_ui_mutant == "refresh" ? Result<publish::PublishReport>(publish::PublishReport{})
                                                                              : publish::refresh(channel);
        wipe(channel.key);
        r.found(report.diagnostics());
        if (report.has_value()) forget_removed_guilds(current.removed_guilds);
        if (report.has_value() && cdn_hosted_on(current.remote)) static_cast<void>(run_cdn_upload(current, r, false, false, {}));
        r.finish(report.has_value(), report.has_value() && report.value().manifest_written ? std::optional<u64>(report.value().serial) : std::nullopt);
    });
}

Status CdnPublisher::start_upload_pieces(bool plan_only) {
    const CdnPublishSettings current = settings();
    if (!remote_target_configured(current.remote)) return Status({blocking(kCdnNotConfigured, "Set up publishing first.")});
    if (!current.remote.enabled) return Status({blocking(kCdnRemoteField, "Turn on Upload it to a web host first.")});
    if (!cdn_staged(current)) return Status({blocking(kCdnNoStaging, "Nothing is prepared for " + current.channel + ". Stage the map first.")});
    auto run = std::make_shared<CdnRun>(std::string{}, std::string{}, current.channel, false);
    return start_task(std::move(run), [current, plan_only](CdnRun& r) {
        const Status uploaded = upload_tail(current, r, UploadHow{false, plan_only, nullptr, true}, {});
        r.finish(uploaded.ok(), std::nullopt);
    });
}

Status CdnPublisher::discard_staging(const fs::path& project_dir) {
    const CdnPublishSettings current = settings();
    if (busy()) return Status({blocking(kCdnBusy, "A publish, stage or upload is still running. Wait for it to finish.")});
    if (cdn_staging_folder(current).empty()) return Status({blocking(kCdnNoStaging, "There is no prepared copy for this channel.")});
    if (Status removed = remove_staging_folder(current, project_dir); !removed.ok()) return removed;
    const std::lock_guard lock(mutex_);
    ++generation_;
    return {};
}

Status CdnPublisher::start_test_connection() {
    const CdnPublishSettings current = settings();
    if (!remote_target_configured(current.remote)) return Status({blocking(kCdnNotConfigured, "Set up publishing first.")});
    auto                     run = std::make_shared<CdnRun>(std::string{}, std::string{}, current.channel, false);
    return start_task(std::move(run), [current](CdnRun& r) {
        r.step("Testing the connection to the web host...");
        const auto fail = [&r](std::span<const Diagnostic> why) {
            r.found(why);
            r.upload_result(false, why.empty() ? std::string("The test stopped.") : why.front().message, nullptr);
            r.finish(false, std::nullopt);
        };
        const publish::S3Settings target = resolve_remote_target(current.remote);
        if (Status valid = publish::validate(target); !valid.ok()) return fail(valid.diagnostics());
        Result<std::pair<publish::S3Credentials, publish::CredSource>> credentials = publish::find_credentials(target);
        if (!credentials.has_value()) return fail(credentials.diagnostics());
        Result<std::unique_ptr<publish::RemoteStore>> remote = publish::s3_remote(target, current.channel, std::move(credentials.value().first));
        if (!remote.has_value()) return fail(remote.diagnostics());
        r.attach_remote(remote.value().get());
        constexpr u64 kManifestCap = 16ull << 20;
        Result<std::optional<publish::StoredObject>> manifest = remote.value()->get("v1/maps/manifest.signed", kManifestCap);
        Result<publish::RemoteListing>                listed = manifest.has_value() ? remote.value()->list("v1/maps/manifest.signed", std::nullopt)
                                                                                    : Result<publish::RemoteListing>(publish::RemoteListing{});
        r.attach_remote(nullptr);
        if (!manifest.has_value()) return fail(manifest.diagnostics());
        if (!listed.has_value()) return fail(listed.diagnostics());
        r.upload_result(true, "Connected to " + remote.value()->describe() + ": the key can read and list what is stored there" +
                                  (manifest.value() ? std::string("; a channel's list of maps is there.") : std::string("; nothing is published there yet.")),
                        nullptr);
        r.finish(true, std::nullopt);
    });
}

void CdnPublisher::cancel() {
    if (std::shared_ptr<CdnRun> run = latest(); run && !run->done()) run->cancel();
}

void CdnPublisher::shutdown() {
    cancel();
    std::thread worker;
    {
        const std::lock_guard lock(mutex_);
        worker = std::move(worker_);
    }
    if (worker.joinable()) worker.join();
}

void CdnPublisher::ask(Ask what) {
    const std::lock_guard lock(mutex_);
    ask_ = what;
}
CdnPublisher::Ask CdnPublisher::take_ask() {
    const std::lock_guard lock(mutex_);
    return std::exchange(ask_, Ask::None);
}
CdnPublisher::Ask CdnPublisher::pending_ask() const {
    const std::lock_guard lock(mutex_);
    return ask_;
}
Status CdnPublisher::import_target(const fs::path& file) {
    CdnPublishSettings next = settings();
    if (Status imported = import_publish_target(next.remote, file); !imported.ok()) return imported;
    set_settings(std::move(next));
    return {};
}
Status CdnPublisher::export_target(const fs::path& file) const { return export_publish_target(settings().remote, file); }
void   CdnPublisher::remove_target() {
    CdnPublishSettings next = settings();
    remove_publish_target(next.remote);
    set_settings(std::move(next));
}
void CdnPublisher::ask_with_path(Ask what, fs::path path) {
    const std::lock_guard lock(mutex_);
    ask_ = what;
    ask_path_ = std::move(path);
}
fs::path CdnPublisher::asked_path() const {
    const std::lock_guard lock(mutex_);
    return ask_path_;
}
void CdnPublisher::ask_signing(Ask what, std::string channel, std::optional<std::array<u8, 8>> key_id) {
    const std::lock_guard lock(mutex_);
    ask_ = what;
    ask_channel_ = std::move(channel);
    ask_key_ = key_id;
}
std::string CdnPublisher::asked_channel() const {
    const std::lock_guard lock(mutex_);
    return ask_channel_;
}
std::optional<std::array<u8, 8>> CdnPublisher::asked_key() const {
    const std::lock_guard lock(mutex_);
    return ask_key_;
}

namespace {

// Acts on `channel` as if it were the current one. Another channel never moves the legacy key_file, which may still
// sign the current channel.
Status on_channel(CdnPublisher& publisher, std::string_view channel, const std::function<Status(CdnPublishSettings&)>& act) {
    if (!is_valid_channel_name(channel)) return Status({blocking(kCdnNoKey, "The channel name '" + std::string(channel) + "' is not valid.")});
    CdnPublishSettings next = publisher.settings();
    const std::string  current = next.channel;
    const fs::path     key_file = next.key_file;
    next.channel = channel;
    if (Status done = act(next); !done.ok()) return done;
    if (channel != current) next.key_file = key_file;
    next.channel = current;
    publisher.set_settings(std::move(next));
    return {};
}

}  // namespace

Status CdnPublisher::change_signing_key(std::string_view channel, const std::array<u8, 8>& key_id) {
    return on_channel(*this, channel, [&](CdnPublishSettings& s) { return change_cdn_signing_key(s, key_id); });
}
Status CdnPublisher::forget_signing_key(const std::array<u8, 8>& key_id) {
    CdnPublishSettings next = settings();
    if (Status forgot = forget_cdn_signing_key(next, key_id); !forgot.ok()) return forgot;
    set_settings(std::move(next));
    return {};
}
Status CdnPublisher::unmark_players(std::string_view channel) {
    return on_channel(*this, channel, [](CdnPublishSettings& s) {
        set_cdn_channel_players(s, false);
        return Status{};
    });
}
Status CdnPublisher::make_test_key(std::string_view channel) {
    return on_channel(*this, channel, [](CdnPublishSettings& s) {
        Result<std::string> made = make_cdn_test_key(s);
        return made.has_value() ? Status{} : Status(diagnostics_of(made));
    });
}

CdnPublisher& cdn_publisher() {
    static CdnPublisher publisher;
    return publisher;
}

}  // namespace echo::ui
