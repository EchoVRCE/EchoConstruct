// The signed release manifest and the download of its files. Nothing fetched here is used before it is checked.
#include "evr_internal.hpp"

#include <algorithm>
#include <cstdlib>
#include <memory>
#include <set>

#include <yyjson.h>

#include "monocypher-ed25519.h"

namespace echo::evr {

using namespace detail;

namespace {

// keys/pinned.txt of their repository, RELEASE. The DEV key beside it signs local test builds and is never accepted.
constexpr std::string_view kReleaseKeyLabel = "RELEASE";
constexpr std::string_view kReleaseKeyBase64 = "4puRi1axlsVTd834wFr4wZfdTaxqijn4Yhyf6iA8QqM=";

// The release current when this was written: an older signed manifest served again is refused.
constexpr std::string_view kOldestVersion = "1.0.1";

constexpr std::string_view kReleasesUrl = "https://github.com/echo-vrce/EVR-Runtime/releases/";
constexpr std::string_view kStorageUrls[] = {"https://release-assets.githubusercontent.com/", "https://objects.githubusercontent.com/"};
constexpr int kMaxRedirects = 5;

struct DocFree { void operator()(yyjson_doc* d) const { yyjson_doc_free(d); } };
using Doc = std::unique_ptr<yyjson_doc, DocFree>;

Doc parse_json(std::string_view text) { return Doc(yyjson_read(text.data(), text.size(), 0)); }

std::optional<std::string> string_member(yyjson_val* object, const char* key) {
    yyjson_val* v = yyjson_obj_get(object, key);
    if (!yyjson_is_str(v)) return std::nullopt;
    return std::string(yyjson_get_str(v), yyjson_get_len(v));
}

std::optional<std::uint64_t> number_member(yyjson_val* object, const char* key) {
    yyjson_val* v = yyjson_obj_get(object, key);
    if (!yyjson_is_uint(v)) return std::nullopt;
    return yyjson_get_uint(v);
}

bool is_plain_char(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-' || c == '+';
}

bool is_device_name(std::string_view name) {
    const std::string stem = lowered(std::string(name.substr(0, name.find('.'))));
    if (stem == "con" || stem == "prn" || stem == "aux" || stem == "nul") return true;
    return stem.size() == 4 && (stem.starts_with("com") || stem.starts_with("lpt")) && stem[3] >= '0' && stem[3] <= '9';
}

bool is_sha256_hex(std::string_view text) {
    return text.size() == 64 && std::all_of(text.begin(), text.end(), [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
}

Problem check_signature(yyjson_val* sigs, std::string_view manifest, const std::array<std::uint8_t, 32>& key) {
    bool labelled = false;
    std::size_t index, count;
    yyjson_val* entry;
    yyjson_arr_foreach(sigs, index, count, entry) {
        if (string_member(entry, "key") != std::string(kReleaseKeyLabel)) continue;
        labelled = true;
        const auto signature = base64_decode(string_member(entry, "sig").value_or(""));
        if (signature && signature->size() == 64 &&
            crypto_ed25519_check(signature->data(), key.data(), reinterpret_cast<const std::uint8_t*>(manifest.data()), manifest.size()) == 0) {
            return {};
        }
    }
    return problem(labelled ? Reason::BadSignature : Reason::NotReleaseKey, kManifestFile);
}

Problem add_files(yyjson_val* list, Release& release, std::set<std::string>& seen) {
    if (!yyjson_is_arr(list)) return problem(Reason::Malformed, "files");
    std::size_t index, count;
    yyjson_val* entry;
    yyjson_arr_foreach(list, index, count, entry) {
        const auto path = string_member(entry, "path"), url = string_member(entry, "url"), sha = string_member(entry, "sha256");
        const auto size = number_member(entry, "size");
        if (!path || !url || !sha || !size) return problem(Reason::Malformed, path.value_or("files"));
        ReleaseFile file{*path, *url, lowered(*sha), *size};
        if (!is_safe_path(file.path) || !seen.insert(lowered(file.path)).second) return problem(Reason::UnsafePath, file.path);
        if (!is_sha256_hex(file.sha256)) return problem(Reason::Malformed, file.path, "sha256");
        if (!is_release_file_url(file.url)) return problem(Reason::ForeignHost, file.url);
        if (file.size > kMaxFileBytes || release.files.size() == kMaxFiles) return problem(Reason::TooLarge, file.path);
        release.total_bytes += file.size;
        if (release.total_bytes > kMaxReleaseBytes) return problem(Reason::TooLarge, release.version);
        release.files.push_back(std::move(file));
    }
    return {};
}

yyjson_val* pc_build(yyjson_val* builds) {
    std::size_t index, count;
    yyjson_val* entry;
    yyjson_arr_foreach(builds, index, count, entry) {
        if (string_member(entry, "platform") == std::string("pc")) return entry;
    }
    return nullptr;
}

HttpReply get_following(std::string_view first, std::uint64_t max_bytes, const Seams& seams, Progress& progress) {
    std::string url(first);
    HttpReply reply;
    for (int hop = 0; hop <= kMaxRedirects; ++hop) {
        if (!is_allowed_address(url)) {
            reply.problem = problem(Reason::ForeignHost, url);
            return reply;
        }
        reply = seams.fetch(url, max_bytes, progress);
        if (!reply.problem.ok()) return reply;
        if (reply.status >= 300 && reply.status < 400) {
            url = reply.location;
            continue;
        }
        if (reply.status != 200) reply.problem = problem(Reason::HttpStatus, url, std::to_string(reply.status));
        else if (reply.body.size() > max_bytes) reply.problem = problem(Reason::TooLarge, url);
        else if (reply.announced && reply.body.size() != *reply.announced) reply.problem = problem(Reason::CutOff, url);
        return reply;
    }
    reply.problem = problem(Reason::HttpStatus, std::string(first), "too many redirects");
    return reply;
}

Problem download_file(const ReleaseFile& file, const fs::path& target, const Seams& seams, Progress& progress) {
    const std::uint64_t before = progress.done;
    if (progress.cancel) return problem(Reason::Cancelled, file.path);
    if (sha256_file(target) != file.sha256) {
        const HttpReply reply = get_following(file.url, file.size, seams, progress);
        if (!reply.problem.ok()) return reply.problem;
        if (reply.body.size() != file.size) return problem(Reason::WrongSize, file.path);
        const std::string_view bytes(reinterpret_cast<const char*>(reply.body.data()), reply.body.size());
        if (sha256_bytes(bytes) != file.sha256) return problem(Reason::WrongHash, file.path);
        if (Problem written = write_file(target, bytes); !written.ok()) return written;
    }
    progress.done = before + file.size;
    return {};
}

void drop_other_downloads(const fs::path& work_dir, std::string_view version) {
    std::vector<fs::path> old;
    std::error_code ec;
    for (fs::directory_iterator it(work_dir / L"downloads", ec), end; !ec && it != end; it.increment(ec)) {
        const std::string name = path_utf8(it->path().filename());
        if (name != version && parse_version(name)) old.push_back(it->path());
    }
    for (const fs::path& dir : old) delete_tree(dir);
}

// A complete release from an earlier own_release, with every file checked again.
std::optional<Release> kept_release(const Seams& seams) {
    std::error_code ec;
    for (fs::directory_iterator it(seams.work_dir / L"downloads", ec), end; !ec && it != end; it.increment(ec)) {
        ReleaseCheck check = verify_files(it->path() / L"files", seams);
        if (check.release && check.release->version == path_utf8(it->path().filename()) && sha256_file(it->path() / kLoaderDll) == seams.loader.sha256)
            return std::move(check.release);
    }
    return std::nullopt;
}

}  // namespace

std::array<std::uint8_t, 32> release_key() {
    const auto bytes = base64_decode(kReleaseKeyBase64);
    if (!bytes || bytes->size() != 32) std::abort();
    std::array<std::uint8_t, 32> key;
    std::copy(bytes->begin(), bytes->end(), key.begin());
    return key;
}

const PinnedLoader& pinned_loader() {
    static const PinnedLoader loader{"https://github.com/echo-vrce/EVR-Runtime/releases/download/v1.0.1/hid.dll",
                                     "565fefa3d894a4c2fd3feed3bcc45c2a51a27967a03fedd6046f46ed85a865ee", 2776064, 1};
    return loader;
}

namespace detail {

bool is_release_file_url(std::string_view url) {
    if (!url.starts_with(kReleasesUrl)) return false;
    url.remove_prefix(kReleasesUrl.size());
    return url.starts_with("download/") && is_safe_path(url);
}

bool is_allowed_address(std::string_view url) {
    for (std::string_view storage : kStorageUrls) {
        if (url.starts_with(storage)) return true;
    }
    return url == kFeedUrl || is_release_file_url(url);
}

bool is_safe_path(std::string_view path) {
    if (path.empty() || path.size() > 180) return false;
    for (;;) {
        const std::size_t slash = path.find('/');
        const std::string_view name = path.substr(0, slash);
        // Covers "." and "..": Windows drops a trailing dot, so "a." would be "a".
        if (name.empty() || name.back() == '.' || !std::all_of(name.begin(), name.end(), is_plain_char) || is_device_name(name)) return false;
        if (slash == std::string_view::npos) return true;
        path.remove_prefix(slash + 1);
    }
}

fs::path download_dir(const fs::path& work_dir, std::string_view version) { return work_dir / L"downloads" / path_from_utf8(version); }

ReleaseCheck verify_envelope(std::string_view envelope, const Seams& seams) {
    if (envelope.size() > kMaxManifestBytes) return {problem(Reason::TooLarge, kManifestFile), {}};
    const Doc outer = parse_json(envelope);
    yyjson_val* root = outer ? yyjson_doc_get_root(outer.get()) : nullptr;
    const auto text = string_member(root, "manifest");
    yyjson_val* sigs = yyjson_obj_get(root, "sigs");
    if (!text || !yyjson_is_arr(sigs)) return {problem(Reason::Malformed, kManifestFile), {}};
    if (Problem signature = check_signature(sigs, *text, seams.key); !signature.ok()) return {signature, {}};

    const Doc inner = parse_json(*text);
    yyjson_val* manifest = inner ? yyjson_doc_get_root(inner.get()) : nullptr;
    const auto schema = number_member(manifest, "schema"), expires = number_member(manifest, "expires");
    const auto version = string_member(manifest, "version"), channel = string_member(manifest, "channel");
    yyjson_val* changelog = yyjson_obj_get(manifest, "changelog");
    if (!schema) return {problem(Reason::Malformed, "schema"), {}};
    if (*schema != 1) return {problem(Reason::UnsupportedFormat, std::to_string(*schema)), {}};
    if (!expires || !version || !channel || !parse_version(*version)) return {problem(Reason::Malformed, kManifestFile), {}};

    Release release;
    release.version = *version;
    release.channel = *channel;
    release.expires = *expires;
    release.commit = string_member(manifest, "commit").value_or("");
    release.title = string_member(changelog, "title").value_or("");
    release.envelope = std::string(envelope);
    std::size_t index, count;
    yyjson_val* note;
    yyjson_arr_foreach(yyjson_obj_get(changelog, "notes"), index, count, note) {
        if (yyjson_is_str(note)) release.notes.emplace_back(yyjson_get_str(note), yyjson_get_len(note));
    }

    yyjson_val* build = pc_build(yyjson_obj_get(manifest, "builds"));
    if (!build) return {problem(Reason::NoPcFiles, release.version), {}};
    if (number_member(build, "loader_abi") != seams.loader.abi) return {problem(Reason::NeedsOtherLoader, release.version), {}};

    std::set<std::string> seen{path_utf8(fs::path(kManifestFile))};
    if (Problem files = add_files(yyjson_obj_get(build, "files"), release, seen); !files.ok()) return {files, {}};
    if (yyjson_val* images = yyjson_obj_get(changelog, "images")) {   // their own updater keeps these in the version folder too
        if (Problem files = add_files(images, release, seen); !files.ok()) return {files, {}};
    }
    if (!seen.contains("evr-runtime.dll")) return {problem(Reason::NoPcFiles, release.version), {}};
    return {{}, std::move(release)};
}

Problem download_release(const Release& release, bool with_loader, const Seams& seams, Progress& progress) {
    const std::uint64_t total = release.total_bytes + (with_loader ? seams.loader.size : 0);
    progress.done = 0;
    progress.total = total;
    std::error_code ec;
    fs::create_directories(seams.work_dir, ec);
    if (seams.free_bytes(seams.work_dir) < total + kSpaceMargin) return problem(Reason::NoSpace, seams.work_dir);

    const fs::path dir = download_dir(seams.work_dir, release.version);
    if (with_loader) {
        const ReleaseFile loader{path_utf8(fs::path(kLoaderDll)), seams.loader.url, seams.loader.sha256, seams.loader.size};
        if (Problem p = download_file(loader, dir / kLoaderDll, seams, progress); !p.ok()) return p;
    }
    for (const ReleaseFile& file : release.files) {
        if (Problem p = download_file(file, dir / L"files" / path_from_utf8(file.path), seams, progress); !p.ok()) return p;
    }
    drop_other_downloads(seams.work_dir, release.version);   // only now: the older one still serves Play when this one fails
    return {};
}

ReleaseCheck verify_files(const fs::path& dir, const Seams& seams) {
    const auto envelope = read_file(dir / kManifestFile, kMaxManifestBytes);
    if (!envelope) return {problem(Reason::FileMissing, dir / kManifestFile), {}};
    ReleaseCheck check = verify_envelope(*envelope, seams);
    if (!check.release) return check;
    for (const ReleaseFile& file : check.release->files) {
        const fs::path path = dir / path_from_utf8(file.path);
        std::error_code ec;
        const std::uintmax_t size = fs::file_size(path, ec);
        if (ec) return {problem(Reason::FileMissing, file.path), {}};
        if (size != file.size) return {problem(Reason::WrongSize, file.path), {}};
        if (sha256_file(path) != file.sha256) return {problem(Reason::WrongHash, file.path), {}};
    }
    return check;
}

ReleaseCheck own_release(const Seams& seams, Progress& progress) {
    std::optional<Release> kept = kept_release(seams);
    if (kept && verify_release(kept->envelope, seams).problem.ok()) return {{}, std::move(kept)};

    ReleaseCheck newest = fetch_release(seams, progress);
    if (newest.release) {
        Problem got = download_release(*newest.release, true, seams, progress);
        if (got.ok()) got = write_file(download_dir(seams.work_dir, newest.release->version) / L"files" / kManifestFile, newest.release->envelope);
        if (got.ok()) return newest;
        newest = {std::move(got), {}};
    }
    if (kept && newest.problem.reason != Reason::Cancelled) return {{}, std::move(kept)};
    return newest;
}

}  // namespace detail

ReleaseCheck verify_release(std::string_view envelope, const Seams& seams) {
    ReleaseCheck check = verify_envelope(envelope, seams);
    if (!check.release) return check;
    const Release& release = *check.release;
    const auto now = std::chrono::duration_cast<std::chrono::seconds>(seams.now.time_since_epoch()).count();
    if (release.channel != "stable") return {problem(Reason::WrongChannel, release.channel), {}};
    if (release.expires <= static_cast<std::uint64_t>(now)) return {problem(Reason::Expired, release.version), {}};
    if (parse_version(release.version) < parse_version(kOldestVersion)) return {problem(Reason::OlderThanInstalled, release.version), {}};
    return check;
}

ReleaseCheck fetch_release(const Seams& seams_in, Progress& progress) {
    const Seams seams = with_defaults(seams_in);
    const HttpReply reply = get_following(kFeedUrl, kMaxManifestBytes, seams, progress);
    if (!reply.problem.ok()) return {reply.problem, {}};
    return verify_release({reinterpret_cast<const char*>(reply.body.data()), reply.body.size()}, seams);
}

ReleaseCheck verify_release_folder(const fs::path& dir, const Seams& seams) {
    ReleaseCheck check = verify_files(dir, seams);
    if (check.release && path_utf8(dir.filename()) != check.release->version) return {problem(Reason::Malformed, dir, check.release->version), {}};
    return check;
}

}  // namespace echo::evr
