#include "nevr_internal.hpp"

#include <algorithm>
#include <map>
#include <process.h>

#include <echo/foundation/outside_name.hpp>
#include <echo/foundation/primitives.hpp>
#include <miniz.h>

namespace echo::nevr {

namespace fs = std::filesystem;

namespace {

constexpr std::string_view kSignedMembers[] = {"install-nevr-runtime.exe", "BugSplat64.dll", "nevr-runtime.dll"};

template <class T>
Result<T> package_fail(std::string code, std::string message, std::string subject = {}) {
    return fail<T>("NEVR.PACKAGE." + code, std::move(message), std::move(subject));
}

template <class T, class U>
Result<T> forward_failure(const Result<U>& r) {
    return Result<T>(std::vector<Diagnostic>(r.diagnostics().begin(), r.diagnostics().end()));
}

bool bytes_match(std::span<const std::uint8_t> bytes, const Artifact& a) {
    return bytes.size() == a.size && hex_lower(sha256_of(bytes)) == a.sha256;
}

struct ZipReader {
    mz_zip_archive zip{};
    bool open = false;
    ~ZipReader() { if (open) mz_zip_reader_end(&zip); }
};

// SHA256SUMS lines are "<hex>  <name>" or "<hex> *<name>"; every line must name a member with that hash.
Status check_sha256sums(std::string_view text, const std::map<std::string, std::string, std::less<>>& member_sha) {
    std::size_t lines = 0;
    while (!text.empty()) {
        const std::size_t end = text.find('\n');
        std::string_view line = text.substr(0, end);
        text.remove_prefix(end == std::string_view::npos ? text.size() : end + 1);
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        if (line.empty()) continue;
        ++lines;
        if (line.size() < 67 || line[64] != ' ' || (line[65] != ' ' && line[65] != '*')) {
            return fail_status("NEVR.PACKAGE.SHA256SUMS", "SHA256SUMS has a line that is not \"<sha256>  <name>\".");
        }
        std::string hash(line.substr(0, 64));
        std::transform(hash.begin(), hash.end(), hash.begin(), [](char c) { return c >= 'A' && c <= 'F' ? char(c - 'A' + 'a') : c; });
        const std::string_view name = line.substr(66);
        const auto it = member_sha.find(name);
        if (!is_sha256_hex(hash) || it == member_sha.end() || it->second != hash) {
            return fail_status("NEVR.PACKAGE.SHA256SUMS", "SHA256SUMS disagrees with the manifest about " + std::string(name) + ".",
                               std::string(name));
        }
    }
    if (lines == 0) return fail_status("NEVR.PACKAGE.SHA256SUMS", "SHA256SUMS is empty.");
    return {};
}

void prune_packages(const fs::path& packages_dir, std::string_view keep) {
    std::vector<std::pair<std::array<std::uint32_t, 3>, fs::path>> others;
    std::error_code ec;
    for (const auto& entry : fs::directory_iterator(packages_dir, ec)) {
        const std::string name = path_utf8(entry.path().filename());
        if (name.size() < 2 || name[0] != 'v' || name.substr(1) == keep || !entry.is_directory(ec)) continue;
        if (const auto v = parse_version(std::string_view(name).substr(1))) others.emplace_back(*v, entry.path());
    }
    std::sort(others.begin(), others.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
    for (std::size_t i = 1; i < others.size(); ++i) fs::remove_all(others[i].second, ec);
}

}  // namespace

Result<VerifiedPackage> verify_package_zip(const fs::path& zip_path, const Artifact& artifact, std::string_view version,
                                           const fs::path& packages_dir, const TrustSeams& seams) {
    if (!parse_version(version)) return package_fail<VerifiedPackage>("VERSION", "The release version " + std::string(version) + " is not X.Y.Z.");
    auto read = fs_bytes::read_all_bytes(zip_path);
    if (!read.ok()) return forward_failure<VerifiedPackage>(read);
    const std::vector<std::uint8_t>& bytes = read.value();
    if (!bytes_match(bytes, artifact)) {
        return package_fail<VerifiedPackage>("DIGEST", "The downloaded " + artifact.name + " does not have the size and sha256 "
                                             "nevr's signed manifest names.", artifact.name);
    }

    std::map<std::string, const Member*, std::less<>> listed;
    std::map<std::string, std::string, std::less<>> member_sha;
    for (const auto& m : artifact.contents) {
        if (!is_plain_relative_path(m.path) || !listed.emplace(m.path, &m).second) {
            return package_fail<VerifiedPackage>("CONTENTS", "The manifest lists " + m.path + " twice or as an unsafe path.", m.path);
        }
        member_sha.emplace(m.path, m.sha256);
    }
    for (std::string_view name : kSignedMembers) {
        if (!listed.count(name)) return package_fail<VerifiedPackage>("CONTENTS", "The manifest does not list " + std::string(name) + ".");
    }
    if (!listed.count("SHA256SUMS")) return package_fail<VerifiedPackage>("CONTENTS", "The manifest does not list SHA256SUMS.");

    ZipReader reader;
    if (!mz_zip_reader_init_mem(&reader.zip, bytes.data(), bytes.size(), 0)) {
        return package_fail<VerifiedPackage>("ZIP", "The downloaded " + artifact.name + " is not a readable zip.");
    }
    reader.open = true;

    const fs::path final_dir = packages_dir / ("v" + std::string(version));
    const fs::path temp_dir = packages_dir / ("v" + std::string(version) + ".tmp-" + std::to_string(_getpid()));
    std::error_code ec;
    fs::create_directories(packages_dir, ec);
    fs::remove_all(temp_dir, ec);
    if (!fs::create_directory(temp_dir, ec)) {
        return package_fail<VerifiedPackage>("WRITE", "Cannot create " + path_utf8(temp_dir) + ".", path_utf8(temp_dir));
    }
    auto refuse = [&](std::string code, std::string message, std::string subject = {}) {
        std::error_code ignore;
        fs::remove_all(temp_dir, ignore);
        return package_fail<VerifiedPackage>(std::move(code), std::move(message), std::move(subject));
    };

    std::map<std::string, bool, std::less<>> seen;
    std::string sha256sums;
    const mz_uint count = mz_zip_reader_get_num_files(&reader.zip);
    for (mz_uint i = 0; i < count; ++i) {
        char name_buf[MZ_ZIP_MAX_ARCHIVE_FILENAME_SIZE];
        const mz_uint needed = mz_zip_reader_get_filename(&reader.zip, i, name_buf, sizeof name_buf);
        mz_zip_archive_file_stat stat{};
        if (needed == 0 || needed >= sizeof name_buf || !mz_zip_reader_file_stat(&reader.zip, i, &stat)) {
            return refuse("MEMBER", "A zip member has a name that is too long or cannot be read.");
        }
        const std::string name(name_buf);
        if (!is_plain_relative_path(name)) return refuse("MEMBER", "The zip holds an unsafe path: " + name, name);
        if (!seen.emplace(name, true).second) return refuse("MEMBER", "The zip holds " + name + " twice.", name);
        const auto it = listed.find(name);
        if (it == listed.end()) return refuse("MEMBER", "The zip holds " + name + ", which the manifest does not list.", name);
        const std::uint32_t type = (stat.m_external_attr >> 16) & 0170000;
        if (stat.m_is_directory || stat.m_is_encrypted || !stat.m_is_supported || (type != 0 && type != 0100000)) {
            return refuse("MEMBER", name + " is not a regular file.", name);
        }
        const Member& member = *it->second;
        if (stat.m_uncomp_size != member.size) return refuse("MEMBER", name + " has a different size than the manifest says.", name);
        std::vector<std::uint8_t> data(static_cast<std::size_t>(member.size));
        if (member.size > 0 && !mz_zip_reader_extract_to_mem(&reader.zip, i, data.data(), data.size(), 0)) {
            return refuse("MEMBER", name + " cannot be extracted.", name);
        }
        if (hex_lower(sha256_of(data)) != member.sha256) return refuse("MEMBER", name + " has a different sha256 than the manifest says.", name);
        if (name == "SHA256SUMS") sha256sums.assign(data.begin(), data.end());
        const fs::path out = temp_dir / path_from_utf8(name);
        fs::create_directories(out.parent_path(), ec);
        Status written = fs_bytes::write_all_bytes(out, data);
        if (!written.ok()) return refuse("WRITE", first_message(written.diagnostics()), name);
    }
    for (const auto& [path, member] : listed) {
        if (!seen.count(path)) return refuse("MEMBER", "The manifest lists " + path + ", which the zip does not hold.", path);
    }
    Status sums = check_sha256sums(sha256sums, member_sha);
    if (!sums.ok()) return refuse("SHA256SUMS", first_message(sums.diagnostics()), "SHA256SUMS");

    VerifiedPackage package;
    package.version = std::string(version);
    package.zip_sha256 = artifact.sha256;
    for (std::string_view name : kSignedMembers) {
        const fs::path file = temp_dir / path_from_utf8(name);
        auto signer = seams.authenticode ? seams.authenticode(file) : verify_authenticode(file);
        if (!signer.ok()) {
            return refuse("AUTHENTICODE", std::string(name) + " has no valid Authenticode signature: "
                          + first_message(signer.diagnostics()), std::string(name));
        }
        package.signers.push_back(std::string(name) + ": " + signer.value());
    }

    const fs::path old_dir = packages_dir / ("v" + std::string(version) + ".old-" + std::to_string(_getpid()));
    const bool had_old = fs::exists(final_dir, ec);
    if (had_old) {
        fs::remove_all(old_dir, ec);
        fs::rename(final_dir, old_dir, ec);
        if (ec) return refuse("WRITE", "Cannot move the previous " + path_utf8(final_dir) + " aside: " + ec.message());
    }
    fs::rename(temp_dir, final_dir, ec);
    if (ec) {
        std::error_code restore;
        if (had_old) fs::rename(old_dir, final_dir, restore);
        return refuse("WRITE", "Cannot rename " + path_utf8(temp_dir) + " to " + path_utf8(final_dir) + ": " + ec.message());
    }
    if (had_old) fs::remove_all(old_dir, ec);
    prune_packages(packages_dir, version);

    package.dir = final_dir;
    package.installer_exe = final_dir / "install-nevr-runtime.exe";
    return package;
}

Result<VerifiedPackage> fetch_and_verify_package(const VerifiedManifest& manifest, std::string_view version, std::string_view kind,
                                                 const fs::path& packages_dir, const TrustSeams& seams, FetchProgress& progress) {
    const auto release = manifest.releases.find(std::string(version));
    if (release == manifest.releases.end()) {
        return package_fail<VerifiedPackage>("RELEASE", "nevr's signed manifest has no release " + std::string(version) + ".");
    }
    const Artifact* artifact = release->second.find(kind);
    if (kind != "windows-zip" || !artifact) {
        return package_fail<VerifiedPackage>("ARTIFACT", "Release " + std::string(version) + " has no " + std::string(kind) + " artifact to install.");
    }
    if (!artifact_path_is_valid(artifact->path, version, kind) || !is_sha256_hex(artifact->sha256) || artifact->size == 0) {
        return package_fail<VerifiedPackage>("ARTIFACT", "The artifact path " + artifact->path + " is not one nevr's manifest may name.",
                                             artifact->path);
    }

    progress.total = artifact->size;
    progress.done = 0;
    ScopedFetchProgress reporting(progress);
    auto attempt = [&](std::string_view url, bool follow_redirects) -> std::optional<std::vector<std::uint8_t>> {
        if (progress.cancel) return std::nullopt;
        auto response = seam_fetch(seams, url, artifact->size, follow_redirects);
        if (!response.ok() || response.value().status != 200 || !bytes_match(response.value().body, *artifact)) return std::nullopt;
        return std::move(response.value().body);
    };
    auto bytes = attempt(seams.base_url + artifact->path, false);
    if (!bytes && !progress.cancel) {
        // Redirects are allowed here: the manifest sha256 decides, not the host.
        auto list = seam_fetch(seams, kGitHubReleasesApi, 4u << 20, false);
        if (list.ok() && list.value().status == 200) {
            const auto asset = find_github_asset(list.value().body, "v" + std::string(version), artifact->name);
            if (asset && asset->browser_download_url.rfind(kGitHubDownloadPrefix, 0) == 0) {
                bytes = attempt(asset->browser_download_url, true);
            }
        }
    }
    if (progress.cancel) return package_fail<VerifiedPackage>("CANCELLED", "The download was cancelled.");
    if (!bytes) {
        return package_fail<VerifiedPackage>("DOWNLOAD", "Could not download " + artifact->name + " with the size and sha256 nevr's "
                                             "signed manifest names, from nevr's server or from GitHub.", artifact->name);
    }
    progress.done = artifact->size;

    std::error_code ec;
    fs::create_directories(packages_dir, ec);
    const fs::path zip = packages_dir / (artifact->name + ".part-" + std::to_string(_getpid()));
    Status written = fs_bytes::write_all_bytes(zip, *bytes);
    if (!written.ok()) return Result<VerifiedPackage>(std::vector<Diagnostic>(written.diagnostics().begin(), written.diagnostics().end()));
    auto package = verify_package_zip(zip, *artifact, version, packages_dir, seams);
    fs::remove(zip, ec);
    return package;
}

}  // namespace echo::nevr
