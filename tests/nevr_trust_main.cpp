// nevr_trust_tests (NEVR_DESIGN 8.1 T5-T10): minisign over nevr's recorded release manifest, the manifest
// policy, the package checks, Authenticode, the plugin-API judgment and the GitHub cross-check. Every check has
// a must-fail arm. Nothing reaches the network: the WinInet fetch is disabled by environment, and every
// request goes to a fixture seam that records it.

#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <string>
#include <string_view>
#include <vector>

#include <windows.h>

#include <echo/distribution/nevr_layout.hpp>
#include <echo/foundation/primitives.hpp>
#include <echo/nevr/nevr_local.hpp>
#include <echo/nevr/nevr_trust.hpp>

#include "../src/nevr/nevr_internal.hpp"
#include "../third_party/miniz/miniz.h"
#include "../third_party/monocypher/src/monocypher-ed25519.h"
#include "../third_party/monocypher/src/monocypher.h"
#include "scratch_dir.hpp"

namespace fs = std::filesystem;
using namespace echo;
using namespace echo::nevr;
using Bytes = std::vector<std::uint8_t>;

namespace {

int g_failed = 0;
int g_passed = 0;

void check(bool ok, const std::string& what) {
    (ok ? g_passed : g_failed)++;
    std::cout << (ok ? "  ok   " : "  FAIL ") << what << std::endl;
}

bool has_code(std::span<const Diagnostic> diags, std::string_view code) {
    for (const auto& d : diags) {
        if (d.code == code) return true;
    }
    return false;
}

Bytes bytes_of(std::string_view s) { return Bytes(s.begin(), s.end()); }
std::string text_of(const Bytes& b) { return std::string(b.begin(), b.end()); }

Bytes read_file(const fs::path& p) {
    auto r = fs_bytes::read_all_bytes(p);
    if (!r.ok()) {
        std::cout << "  cannot read " << path_utf8(p) << std::endl;
        std::exit(2);
    }
    return r.value();
}

std::string base64(std::span<const std::uint8_t> in) {
    static constexpr char kAlphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    for (std::size_t i = 0; i < in.size(); i += 3) {
        const std::uint32_t n = (std::uint32_t(in[i]) << 16) | (i + 1 < in.size() ? std::uint32_t(in[i + 1]) << 8 : 0)
                              | (i + 2 < in.size() ? std::uint32_t(in[i + 2]) : 0);
        out += kAlphabet[(n >> 18) & 63];
        out += kAlphabet[(n >> 12) & 63];
        out += i + 1 < in.size() ? kAlphabet[(n >> 6) & 63] : '=';
        out += i + 2 < in.size() ? kAlphabet[n & 63] : '=';
    }
    return out;
}

std::string sha_hex(const Bytes& b) { return hex_lower(sha256_of(b)); }

// A minisign signer with a fixed-seed TEST key: never one of the release pins.
struct TestKey {
    std::uint8_t secret[64];
    PinnedKey pin;
    explicit TestKey(std::uint8_t seed_byte) {
        std::uint8_t seed[32];
        std::memset(seed, seed_byte, sizeof seed);
        pin.label = "TEST";
        crypto_ed25519_key_pair(secret, pin.public_key.data(), seed);
        for (std::size_t i = 0; i < 8; ++i) pin.key_id[i] = std::uint8_t(0xA0 + seed_byte + i);
    }
    std::string sign(const Bytes& file, std::string_view comment, char alg_second = 'D') const {
        std::uint8_t digest[64];
        crypto_blake2b(digest, sizeof digest, file.data(), file.size());
        Bytes blob = {'E', std::uint8_t(alg_second)};
        blob.insert(blob.end(), pin.key_id.begin(), pin.key_id.end());
        std::uint8_t sig[64];
        crypto_ed25519_sign(sig, secret, digest, sizeof digest);
        blob.insert(blob.end(), sig, sig + 64);
        Bytes global_msg(sig, sig + 64);
        global_msg.insert(global_msg.end(), comment.begin(), comment.end());
        std::uint8_t global[64];
        crypto_ed25519_sign(global, secret, global_msg.data(), global_msg.size());
        return "untrusted comment: signature from test key\n" + base64(blob) + "\ntrusted comment: " + std::string(comment) + "\n"
             + base64(std::span<const std::uint8_t>(global, 64)) + "\n";
    }
};

std::chrono::system_clock::time_point at_utc(int year, int month, int day) {
    std::tm t{};
    t.tm_year = year - 1900;
    t.tm_mon = month - 1;
    t.tm_mday = day;
    return std::chrono::system_clock::from_time_t(_mkgmtime(&t));
}

struct Synthetic {
    std::uint64_t version = 37;
    std::string expires = "2030-01-01T00:00:00Z";
    std::string stable = "1.2.3";
    std::string release = "1.2.3";
    std::string zip_path = "v1.2.3/nevr-runtime-v1.2.3-windows.zip";
    std::string zip_sha = std::string(64, 'a');
    std::uint64_t zip_size = 100;
    std::string contents_json = "[]";
    std::string revoked = "";
};

Bytes make_manifest(const Synthetic& s) {
    return bytes_of("{\"schema_version\":1,\"product\":\"nevr-runtime\",\"manifest_version\":" + std::to_string(s.version)
        + ",\"expires\":\"" + s.expires + "\",\"channels\":{\"stable\":\"" + s.stable + "\"},\"releases\":{\"" + s.release
        + "\":{\"version\":\"" + s.release + "\",\"tag\":\"v" + s.release + "\",\"artifacts\":[{\"name\":\"nevr-runtime-v"
        + s.release + "-windows.zip\",\"kind\":\"windows-zip\",\"platform\":\"windows-x86_64\",\"path\":\"" + s.zip_path
        + "\",\"sha256\":\"" + s.zip_sha + "\",\"size\":" + std::to_string(s.zip_size) + ",\"contents\":" + s.contents_json
        + "}]}}" + (s.revoked.empty() ? "" : ",\"revoked_keys\":[\"" + s.revoked + "\"]") + "}");
}

// The fixture network: URL -> response; anything else is recorded as a stray request.
struct FixtureNet {
    std::map<std::string, Result<HttpResponse>> routes;
    std::vector<std::string> requested, strays;
    std::vector<bool> redirects;
    void serve(const std::string& url, Bytes body, int status = 200, std::string etag = {}) {
        HttpResponse r;
        r.status = status;
        r.body = std::move(body);
        r.etag = std::move(etag);
        routes[url] = r;
    }
    void down(const std::string& url) { routes[url] = fail<HttpResponse>("NEVR.HTTP", "unreachable (fixture)"); }
    TrustSeams seams(std::span<const PinnedKey> pins) {
        TrustSeams s;
        s.base_url = "https://fixture.invalid/nevr-runtime/";
        s.pins = pins;
        s.fetch = [this](std::string_view url, std::uint64_t max_bytes, bool follow, std::string_view) -> Result<HttpResponse> {
            requested.emplace_back(url);
            redirects.push_back(follow);
            const auto it = routes.find(std::string(url));
            if (it == routes.end()) {
                strays.emplace_back(url);
                return fail<HttpResponse>("NEVR.HTTP", "no fixture for this URL");
            }
            if (it->second.ok() && it->second.value().body.size() > max_bytes) return fail<HttpResponse>("NEVR.HTTP", "over the cap");
            return it->second;
        };
        s.authenticode = [](const fs::path&) -> Result<std::string> { return std::string("CN=Test Signer"); };
        return s;
    }
};

const std::string kFixtureBase = "https://fixture.invalid/nevr-runtime/";

Bytes github_releases(const std::string& tag, const std::string& asset, const std::string& digest, const std::string& url = {}) {
    return bytes_of("[{\"tag_name\":\"" + tag + "\",\"assets\":[{\"name\":\"" + asset + "\",\"digest\":\"" + digest
                    + "\",\"browser_download_url\":\"" + url + "\"}]}]");
}

// ---------- T5: minisign against the recorded release manifest with the production pins.
void t5_minisign(const fs::path& data) {
    const Bytes manifest = read_file(data / "manifest_v36.json");
    const std::string sig = text_of(read_file(data / "manifest_v36.json.sig"));
    const auto pins = release_pins();
    check(pins.size() == 3 && hex_lower(pins[0].key_id) == "c0ee9c8547023d34" && hex_lower(pins[1].key_id) == "3e72af45f3a77255"
          && hex_lower(pins[2].key_id) == "410cace100e5977f",
          "T5 pins: K1, K2, KR carry the file-order key ids of verifying-a-release.md");
    std::string comment;
    check(verify_minisign(manifest, sig, pins, {}, &comment) == SigCheck::Ok && comment.find("manifest_version=36") != std::string::npos,
          "T5 the recorded manifest v36 verifies with the production pins");

    Bytes flipped = manifest;
    flipped[flipped.size() / 2] ^= 1;
    check(verify_minisign(flipped, sig, pins, {}) == SigCheck::BadSignature, "T5 must-fail: one flipped body byte is BadSignature");

    std::string edited = sig;
    edited.replace(edited.find("manifest_version=36"), 19, "manifest_version=37");
    check(verify_minisign(manifest, edited, pins, {}) == SigCheck::BadTrustedComment,
          "T5 must-fail: an edited trusted comment is BadTrustedComment");

    const TestKey test(1);
    check(verify_minisign(manifest, sig, std::span<const PinnedKey>(&test.pin, 1), {}) == SigCheck::UnknownKey,
          "T5 must-fail: a key id no pin carries is UnknownKey");

    const std::vector<std::string> revoked = {"C0EE9C8547023D34"};
    check(verify_minisign(manifest, sig, pins, revoked) == SigCheck::RevokedKey, "T5 must-fail: a revoked K1 is RevokedKey");

    const std::size_t line2 = sig.find('\n') + 1;
    const std::size_t line2_end = sig.find('\n', line2);
    auto blob = base64_decode(sig.substr(line2, line2_end - line2));
    (*blob)[1] = 'd';
    std::string legacy = sig.substr(0, line2) + base64(*blob) + sig.substr(line2_end);
    check(verify_minisign(manifest, legacy, pins, {}) == SigCheck::WrongAlgorithm, "T5 must-fail: an \"Ed\" algorithm is WrongAlgorithm");

    check(verify_minisign(manifest, sig.substr(0, line2_end), pins, {}) == SigCheck::Malformed,
          "T5 must-fail: a signature without its trusted-comment lines is Malformed");

    auto verified = verify_manifest(manifest, sig, pins, ManifestState{}, at_utc(2026, 11, 10));
    const Artifact* zip = verified.ok() ? verified.value().releases.at("6.16.5").find("windows-zip") : nullptr;
    check(verified.ok() && verified.value().channels.at("stable") == "6.16.5" && verified.value().manifest_version == 36 && zip
              && zip->size == 12655867 && zip->contents.size() > 5,
          "T5 the recorded manifest passes the whole policy: stable 6.16.5, its windows-zip with its members");
}

// ---------- T6: manifest policy on test-key-signed synthetic manifests.
void t6_policy(const fs::path& scratch) {
    const TestKey key(2);
    const std::span<const PinnedKey> pins(&key.pin, 1);
    const auto now = at_utc(2027, 1, 1);
    ManifestState stored;
    stored.highest_version = 36;
    auto verify = [&](const Synthetic& s, const ManifestState& st, std::chrono::system_clock::time_point when) {
        const Bytes m = make_manifest(s);
        return verify_manifest(m, key.sign(m, "test"), pins, st, when);
    };
    auto good = verify(Synthetic{}, stored, now);
    check(good.ok() && good.value().channels.at("stable") == "1.2.3", "T6 version 37 over a stored 36, unexpired, stable listed, good path: Ok");

    Synthetic older;
    older.version = 35;
    check(has_code(verify(older, ManifestState{}, now).diagnostics(), "NEVR.MANIFEST.ROLLBACK"),
          "T6 must-fail: version 35 under the compiled floor 36 is a rollback");
    Synthetic equal;
    equal.version = 36;
    ManifestState stored37;
    stored37.highest_version = 37;
    check(has_code(verify(equal, stored37, now).diagnostics(), "NEVR.MANIFEST.ROLLBACK"), "T6 must-fail: version 36 under a stored 37 is a rollback");
    check(has_code(verify(Synthetic{}, stored, at_utc(2030, 1, 2)).diagnostics(), "NEVR.MANIFEST.EXPIRED"),
          "T6 must-fail: now after expires is refused");
    Synthetic no_channel;
    no_channel.stable = "9.9.9";
    check(has_code(verify(no_channel, stored, now).diagnostics(), "NEVR.MANIFEST.CHANNEL"), "T6 must-fail: stable not in releases is refused");
    Synthetic dotdot;
    dotdot.zip_path = "../x";
    check(has_code(verify(dotdot, stored, now).diagnostics(), "NEVR.MANIFEST.ARTIFACT"), "T6 must-fail: path ../x is refused");
    Synthetic other_host;
    other_host.zip_path = "https://example.com/v1.2.3/nevr-runtime-v1.2.3-windows.zip";
    check(has_code(verify(other_host, stored, now).diagnostics(), "NEVR.MANIFEST.ARTIFACT"), "T6 must-fail: a path on another host is refused");
    Synthetic trailing;
    trailing.zip_path = "v1.2.3/nevr-runtime-v1.2.3-windows.zip\\n";   // JSON-escaped: the parsed path ends in a newline
    check(has_code(verify(trailing, stored, now).diagnostics(), "NEVR.MANIFEST.ARTIFACT"), "T6 must-fail: a path with a trailing newline is refused");

    const Bytes m = make_manifest(Synthetic{});
    check(has_code(verify_manifest(m, key.sign(m, "test"), release_pins(), stored, now).diagnostics(), "NEVR.MANIFEST.SIGNATURE"),
          "T6 must-fail: the production pins reject a test-signed manifest");

    const fs::path state = scratch / "t6_state";
    Synthetic revoking;
    revoking.revoked = "0011223344556677";
    auto first = verify(revoking, ManifestState{}, now);
    const bool stored_ok = first.ok() && store_manifest_state(state, first.value()).ok();
    const ManifestState loaded = load_manifest_state(state);
    check(stored_ok && loaded.highest_version == 37 && loaded.revoked_key_ids_hex == std::vector<std::string>{"0011223344556677"},
          "T6 the stored state holds the highest version and the revoked keys");
    fs_bytes::write_all_bytes(state / "state.json", bytes_of("{ not json"));
    check(load_manifest_state(state).highest_version == UINT64_MAX, "T6 must-fail: an unreadable state file is never a fresh install");
}

// ---------- T7: package verification on a miniz-built scratch zip.
struct ZipMember { std::string name; Bytes data; };

Bytes build_zip(const std::vector<ZipMember>& members) {
    mz_zip_archive zip{};
    mz_zip_writer_init_heap(&zip, 0, 0);
    for (const auto& m : members) mz_zip_writer_add_mem(&zip, m.name.c_str(), m.data.data(), m.data.size(), static_cast<mz_uint>(MZ_DEFAULT_COMPRESSION));
    void* buf = nullptr;
    size_t size = 0;
    mz_zip_writer_finalize_heap_archive(&zip, &buf, &size);
    Bytes out(static_cast<std::uint8_t*>(buf), static_cast<std::uint8_t*>(buf) + size);
    mz_free(buf);
    mz_zip_writer_end(&zip);
    return out;
}

struct PackageCase {
    std::vector<ZipMember> zip_members;
    std::vector<Member> listed;
};

PackageCase good_package() {
    PackageCase c;
    c.zip_members = {{"install-nevr-runtime.exe", bytes_of("installer bytes")}, {"BugSplat64.dll", bytes_of("host bytes")},
                     {"nevr-runtime.dll", bytes_of("runtime bytes")}, {"README.txt", bytes_of("read me")}};
    std::string sums;
    for (const auto& m : c.zip_members) sums += sha_hex(m.data) + "  " + m.name + "\n";
    c.zip_members.push_back({"SHA256SUMS", bytes_of(sums)});
    for (const auto& m : c.zip_members) c.listed.push_back(Member{m.name, sha_hex(m.data), m.data.size()});
    return c;
}

Artifact artifact_for(const Bytes& zip, const std::vector<Member>& listed) {
    Artifact a;
    a.name = "nevr-runtime-v1.2.3-windows.zip";
    a.kind = "windows-zip";
    a.path = "v1.2.3/nevr-runtime-v1.2.3-windows.zip";
    a.sha256 = sha_hex(zip);
    a.size = zip.size();
    a.contents = listed;
    return a;
}

bool no_package_left(const fs::path& packages) {
    std::error_code ec;
    for (const auto& e : fs::directory_iterator(packages, ec)) {
        if (e.is_directory()) return false;
    }
    return true;
}

void t7_package(const fs::path& scratch) {
    FixtureNet net;
    const TestKey key(3);
    TrustSeams seams = net.seams(std::span<const PinnedKey>(&key.pin, 1));
    int n = 0;
    auto run = [&](const PackageCase& c, const TrustSeams& s, fs::path* packages_out = nullptr, const Artifact* override_artifact = nullptr) {
        const fs::path packages = scratch / ("t7_" + std::to_string(n++));
        fs::create_directories(packages);
        const Bytes zip = build_zip(c.zip_members);
        const fs::path zip_path = packages / "download.zip";
        fs_bytes::write_all_bytes(zip_path, zip);
        if (packages_out) *packages_out = packages;
        const Artifact a = override_artifact ? *override_artifact : artifact_for(zip, c.listed);
        auto r = verify_package_zip(zip_path, a, "1.2.3", packages, s);
        fs::remove(zip_path);
        return r;
    };

    fs::path packages;
    const PackageCase good = good_package();
    {
        const fs::path pre = scratch / "t7_0";
        fs::create_directories(pre / "v1.0.0");
        fs::create_directories(pre / "v1.1.0");
    }
    auto ok = run(good, seams, &packages);
    check(ok.ok() && ok.value().dir == packages / "v1.2.3" && fs::exists(packages / "v1.2.3" / "nevr-runtime.dll")
              && ok.value().installer_exe == packages / "v1.2.3" / "install-nevr-runtime.exe" && ok.value().signers.size() == 3
              && !fs::exists(packages / "v1.0.0") && fs::exists(packages / "v1.1.0"),
          "T7 a matching zip verifies, lands in v1.2.3, and the two newest packages are kept");

    auto refused = [&](const PackageCase& c, std::string_view code, const std::string& what, const TrustSeams& s) {
        fs::path dir;
        auto r = run(c, s, &dir);
        check(!r.ok() && has_code(r.diagnostics(), code) && no_package_left(dir), "T7 must-fail: " + what + " is refused, no v<ver> folder left");
    };
    PackageCase extra = good;
    extra.zip_members.push_back({"extra.dll", bytes_of("x")});
    refused(extra, "NEVR.PACKAGE.MEMBER", "an extra member", seams);
    PackageCase missing = good;
    missing.zip_members.erase(missing.zip_members.begin() + 3);
    refused(missing, "NEVR.PACKAGE.MEMBER", "a missing member", seams);
    PackageCase size = good;
    size.listed[3].size += 1;
    refused(size, "NEVR.PACKAGE.MEMBER", "a size mismatch", seams);
    PackageCase dotdot = good;
    dotdot.zip_members.push_back({"../evil.txt", bytes_of("x")});
    refused(dotdot, "NEVR.PACKAGE.MEMBER", "a ../ member", seams);
    {
        // miniz will not write a backslash name, so a same-length stand-in is patched to "..\" in the archive bytes.
        PackageCase backslash = good;
        backslash.zip_members.push_back({"..|evil.txt", bytes_of("x")});
        Bytes zip = build_zip(backslash.zip_members);
        std::size_t patched = 0;
        for (std::size_t i = 0; i + 3 <= zip.size(); ++i) {
            if (zip[i] == '.' && zip[i + 1] == '.' && zip[i + 2] == '|') { zip[i + 2] = '\\'; ++patched; }
        }
        const fs::path dir = scratch / "t7_backslash";
        fs::create_directories(dir);
        fs_bytes::write_all_bytes(dir / "download.zip", zip);
        auto r = verify_package_zip(dir / "download.zip", artifact_for(zip, good.listed), "1.2.3", dir, seams);
        fs::remove(dir / "download.zip");
        check(patched == 2 && !r.ok() && has_code(r.diagnostics(), "NEVR.PACKAGE.MEMBER") && no_package_left(dir),
              "T7 must-fail: a ..\\ member is refused, no v<ver> folder left");
    }
    PackageCase sums = good;
    sums.zip_members[4].data = bytes_of(std::string(64, '0') + "  README.txt\n");
    sums.listed[4] = Member{"SHA256SUMS", sha_hex(sums.zip_members[4].data), sums.zip_members[4].data.size()};
    refused(sums, "NEVR.PACKAGE.SHA256SUMS", "a SHA256SUMS mismatch", seams);
    TrustSeams invalid_sig = seams;
    invalid_sig.authenticode = [](const fs::path&) { return fail<std::string>("NEVR.AUTHENTICODE.INVALID", "seam: Invalid"); };
    refused(good, "NEVR.PACKAGE.AUTHENTICODE", "seam Authenticode = Invalid", invalid_sig);
    {
        fs::path dir;
        const Bytes zip = build_zip(good.zip_members);
        Artifact wrong = artifact_for(zip, good.listed);
        wrong.sha256 = std::string(64, 'b');
        auto r = run(good, seams, &dir, &wrong);
        check(!r.ok() && has_code(r.diagnostics(), "NEVR.PACKAGE.DIGEST") && no_package_left(dir),
              "T7 must-fail: a zip whose sha256 is not the manifest's is refused");
    }

    // fetch_and_verify_package: nevr's server first, then the GitHub asset with redirects allowed.
    const Bytes zip = build_zip(good.zip_members);
    Synthetic s;
    s.zip_sha = sha_hex(zip);
    s.zip_size = zip.size();
    std::string contents = "[";
    for (const auto& m : good.listed) {
        contents += (contents.size() > 1 ? "," : "") + std::string("{\"path\":\"") + m.path + "\",\"sha256\":\"" + m.sha256
                  + "\",\"size\":" + std::to_string(m.size) + "}";
    }
    s.contents_json = contents + "]";
    const Bytes m = make_manifest(s);
    auto manifest = verify_manifest(m, key.sign(m, "test"), std::span<const PinnedKey>(&key.pin, 1), ManifestState{}, at_utc(2027, 1, 1));
    FetchProgress progress;
    net.serve(kFixtureBase + s.zip_path, zip);
    auto fetched = manifest.ok() ? fetch_and_verify_package(manifest.value(), "1.2.3", "windows-zip", scratch / "t7_fetch", seams, progress)
                                 : Result<VerifiedPackage>{};
    check(fetched.ok() && fs::exists(scratch / "t7_fetch" / "v1.2.3" / "SHA256SUMS") && progress.done == zip.size(),
          "T7 fetch from nevr's server, verified and extracted");

    const std::string gh_url = std::string(kGitHubDownloadPrefix) + "v1.2.3/nevr-runtime-v1.2.3-windows.zip";
    net.serve(kFixtureBase + s.zip_path, {}, 404);
    net.serve(std::string(kGitHubReleasesApi), github_releases("v1.2.3", "nevr-runtime-v1.2.3-windows.zip", "sha256:" + s.zip_sha, gh_url));
    net.serve(gh_url, zip);
    net.redirects.clear();
    net.requested.clear();
    auto fallback = fetch_and_verify_package(manifest.value(), "1.2.3", "windows-zip", scratch / "t7_fallback", seams, progress);
    check(fallback.ok() && net.requested.size() == 3 && net.requested[2] == gh_url && net.redirects[2] && !net.redirects[0],
          "T7 the GitHub asset is the fallback, fetched with redirects allowed; nevr's server without");
    Bytes padded = zip;
    padded.push_back(0);
    net.serve(gh_url, padded);
    auto padded_r = fetch_and_verify_package(manifest.value(), "1.2.3", "windows-zip", scratch / "t7_padded", seams, progress);
    check(!padded_r.ok() && has_code(padded_r.diagnostics(), "NEVR.PACKAGE.DOWNLOAD") && no_package_left(scratch / "t7_padded"),
          "T7 must-fail: a download one byte over the manifest size is refused");
    check(net.strays.empty(), "T7 every request went to a fixture URL");
}

// ---------- T8: the real WinVerifyTrust on an unsigned copy.
void t8_authenticode(const fs::path& scratch) {
    wchar_t self[MAX_PATH];
    GetModuleFileNameW(nullptr, self, MAX_PATH);
    const fs::path copy = scratch / "unsigned_copy.exe";
    fs::copy_file(self, copy, fs::copy_options::overwrite_existing);
    auto r = verify_authenticode(copy);
    check(!r.ok() && has_code(r.diagnostics(), "NEVR.AUTHENTICODE.NOT_SIGNED"), "T8 must-fail: the real verify_authenticode says NotSigned on an unsigned copy");
}

// ---------- T9: plugin API parse and judgment.
void t9_compat(const fs::path& source) {
    const fs::path header = source / "third_party" / "nevr-sdk" / "include" / "nevr" / "plugin_interface.h";
    const std::string text = text_of(read_file(header));
    check(parse_plugin_api_version(text) == 8u, "T9 the vendored plugin_interface.h parses as API 8");
    check(judge_compat(8, 8, 6).verdict == Compat::Compatible, "T9 API 8 is Compatible");
    const auto degraded = judge_compat(7, 8, 6);
    check(degraded.verdict == Compat::Compatible && degraded.why.find("missing") != std::string::npos, "T9 API 7 is Compatible-degraded");

    const std::string no_define = " * Bump NEVR_PLUGIN_API_VERSION when the context grows.\n#define NEVR_PLUGIN_API_VERSION_MIN 6\n";
    const auto unknown = parse_plugin_api_version(no_define);
    check(!unknown && judge_compat(unknown, 8, 6).verdict == Compat::UnknownHeldBack,
          "T9 must-fail: a header without the define gives nullopt, judged UnknownHeldBack");
    check(!parse_plugin_api_version("#define NEVR_PLUGIN_API_VERSION 8\n#define NEVR_PLUGIN_API_VERSION 9\n"),
          "T9 must-fail: two different defines leave the API unknown");
    check(judge_compat(9, 8, 6).verdict == Compat::NewerApiHeldBack, "T9 must-fail: API 9 is held");
    check(judge_compat(5, 8, 6).verdict == Compat::TooOld, "T9 must-fail: API 5 is TooOld");

    FixtureNet net;
    TrustSeams seams = net.seams(release_pins());
    net.serve(plugin_header_url("v6.16.5"), bytes_of("#define NEVR_PLUGIN_API_VERSION 8\n"));
    check(check_compat(seams, "v6.16.5").verdict == Compat::Compatible, "T9 check_compat fetches the tag's header: Compatible");
    net.down(plugin_header_url("v6.17.0"));
    check(check_compat(seams, "v6.17.0").verdict == Compat::UnknownHeldBack, "T9 must-fail: an unreachable header is UnknownHeldBack");
    const std::size_t before = net.requested.size();
    check(check_compat(seams, "../../x").verdict == Compat::UnknownHeldBack && net.requested.size() == before,
          "T9 must-fail: a tag that is not v<X.Y.Z> is never fetched");
    check(net.strays.empty(), "T9 every request went to a fixture URL");
}

// ---------- T10: check_latest and the GitHub cross-check.
void t10_latest(const fs::path& scratch) {
    const TestKey key(4);
    const std::span<const PinnedKey> pins(&key.pin, 1);
    const auto now = at_utc(2027, 1, 1);
    Synthetic s;
    const Bytes m = make_manifest(s);
    const std::string sig = key.sign(m, "test");
    const std::string asset = "nevr-runtime-v1.2.3-windows.zip";
    auto network = [&](FixtureNet& net, const std::string& digest) {
        net.serve(kFixtureBase + "manifest.json", m);
        net.serve(kFixtureBase + "manifest.json.sig", bytes_of(sig));
        net.serve(std::string(kGitHubReleasesApi), github_releases("v1.2.3", asset, digest), 200, "\"etag-1\"");
        net.serve(std::string(kGitHubLatestApi), bytes_of("{\"tag_name\":\"v1.2.2\"}"));
    };

    FixtureNet agree;
    network(agree, "sha256:" + s.zip_sha);
    TrustSeams seams = agree.seams(pins);
    auto ok = check_latest(seams, scratch / "t10_agree", now, true);
    check(ok.state == LatestCheck::State::Verified && ok.stable == "1.2.3" && ok.github_digest_agrees == true
              && ok.github_latest_tag == "v1.2.2" && fs::exists(scratch / "t10_agree" / "state.json"),
          "T10 GitHub's digest equals the manifest's: Verified and agreeing, the state stored");

    FixtureNet offline_gh;
    network(offline_gh, "sha256:" + s.zip_sha);
    offline_gh.down(std::string(kGitHubReleasesApi));
    offline_gh.down(std::string(kGitHubLatestApi));
    auto alone = check_latest(offline_gh.seams(pins), scratch / "t10_ghdown", now, true);
    check(alone.state == LatestCheck::State::Verified && !alone.github_digest_agrees && !alone.notes.empty(),
          "T10 GitHub unreachable: Verified on the manifest alone, with a note");

    FixtureNet disagree;
    network(disagree, "sha256:" + std::string(64, 'f'));
    auto bad = check_latest(disagree.seams(pins), scratch / "t10_disagree", now, true);
    bool noted = false;
    for (const auto& n : bad.notes) noted = noted || n.find("Sources disagree") != std::string::npos;
    check(bad.github_digest_agrees == false && noted, "T10 must-fail: an unequal digest is sources_disagree");

    FixtureNet down;
    down.down(kFixtureBase + "manifest.json");
    down.down(kFixtureBase + "manifest.json.sig");
    down.down(std::string(kGitHubReleasesApi));
    down.down(std::string(kGitHubLatestApi));
    const fs::path fresh_root = scratch / "t10_offline";
    auto offline = check_latest(down.seams(pins), fresh_root, now, true);
    check(offline.state == LatestCheck::State::Offline && !offline.manifest && offline.stable.empty(),
          "T10 offline: no manifest, nothing to install");

    auto cached = check_latest(down.seams(pins), scratch / "t10_agree", now + std::chrono::hours(2), false);
    check(cached.state == LatestCheck::State::Verified && cached.stable == "1.2.3" && cached.github_digest_agrees == true,
          "T10 within 24 h the stored verified result is used and the network is not needed");
    auto stale = check_latest(down.seams(pins), scratch / "t10_agree", now + std::chrono::hours(25), false);
    check(stale.state == LatestCheck::State::Offline, "T10 must-fail: after 24 h the check goes to the network (here: offline)");

    FixtureNet replay;
    network(replay, "sha256:" + s.zip_sha);
    Synthetic same_version = s;
    same_version.zip_size = 101;
    const Bytes other = make_manifest(same_version);
    replay.serve(kFixtureBase + "manifest.json", other);
    replay.serve(kFixtureBase + "manifest.json.sig", bytes_of(key.sign(other, "test")));
    auto swapped = check_latest(replay.seams(pins), scratch / "t10_agree", now, true);
    check(swapped.state == LatestCheck::State::Unverified && !swapped.manifest,
          "T10 must-fail: the same manifest_version with different bytes is refused");

    FixtureNet tampered;
    network(tampered, "sha256:" + s.zip_sha);
    Bytes flipped = m;
    flipped[10] ^= 1;
    tampered.serve(kFixtureBase + "manifest.json", flipped);
    auto refused = check_latest(tampered.seams(pins), scratch / "t10_tampered", now, true);
    check(refused.state == LatestCheck::State::Unverified && refused.stable.empty() && !fs::exists(scratch / "t10_tampered" / "state.json"),
          "T10 must-fail: a tampered manifest is refused and nothing is stored");

    for (FixtureNet* net : {&agree, &offline_gh, &disagree, &down, &replay, &tampered}) {
        for (const auto& url : net->requested) {
            if (url.rfind(kFixtureBase, 0) != 0 && url != kGitHubReleasesApi && url != kGitHubLatestApi) net->strays.push_back(url);
        }
        if (!net->strays.empty()) std::cout << "  stray request " << net->strays.front() << std::endl;
    }
    check(agree.strays.empty() && offline_gh.strays.empty() && disagree.strays.empty() && down.strays.empty() && replay.strays.empty()
              && tampered.strays.empty(),
          "T10 every request went to a fixture URL");
}

void write_dummy(const fs::path& path) { std::ofstream(path, std::ios::binary) << "x"; }

// --mutant game-root-only resolves BIN the old way (<game>\bin\win10 always).
void t11_detect_game_forms(const fs::path& scratch, bool game_root_only) {
    wchar_t exe[MAX_PATH]{};
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    const fs::path fake_host = fs::path(exe).parent_path() / "play_fake_nevr_host.dll";
    const fs::path game = scratch / "t11_game";
    const fs::path bin = game / "bin" / "win10";
    const fs::path nevr_root = scratch / "t11_nevr";
    std::error_code ec;
    fs::create_directories(bin, ec);
    fs::create_directories(nevr_root, ec);
    write_dummy(bin / "echovr.exe");
    write_dummy(nevr_root / "nevr-runtime.dll");
    fs::copy_file(fake_host, bin / "BugSplat64.dll", fs::copy_options::overwrite_existing, ec);
    check(!ec, "T11 the fake nEVR host is copied in as BIN\\BugSplat64.dll");

    for (const auto& [given, form] : {std::pair{game, "the install root"}, std::pair{bin, "bin\\win10 itself"}}) {
        const fs::path resolved = game_root_only ? given / "bin" / "win10" : game_bin_dir(given);
        const NevrInstallState state = detect_nevr(resolved, nevr_root, {});
        check(resolved == bin && state.status == NevrStatus::Installed,
              std::string("T11 a game folder given as ") + form + " finds the installed nevr host");
    }
    const fs::path no_game = scratch / "t11_no_game";
    check(game_bin_dir(no_game) == no_game / "bin" / "win10" && detect_nevr(game_bin_dir(no_game), nevr_root, {}).status == NevrStatus::Absent,
          "T11 a folder without echovr.exe keeps the bin\\win10 default and reads absent");
}

void write_text(const fs::path& path, std::string_view text) {
    std::error_code ec;
    fs::create_directories(path.parent_path(), ec);
    std::ofstream(path, std::ios::binary) << text;
}

std::string read_all(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

// nevr reads every folder of <nevr root>\content as a content pack: our old root there was refused, and so was any real pack
// beside it (several_packs). --mutant old-root checks the old root; --mutant no-migrate skips the install flow's move.
void t12_loader_root_outside_content(const fs::path& scratch, std::string_view mutant) {
    const fs::path nevr_root = scratch / "t12_nevr";
    const fs::path old_root = nevr_root / "content" / "echomaps";
    const fs::path new_root = loader_root(nevr_root);
    const fs::path pack = nevr_root / "content" / "EchoCombat" / "content.json";
    write_text(old_root / "maps" / "alpha.kfclvl", "alpha map");
    write_text(old_root / "maps" / "beta.kfclvl", "beta map, older");
    write_text(old_root / "index.json", "{\"maps\":[]}");
    write_text(old_root / "EchoMapLoader.log", "old log");
    write_text(old_root / "cache" / "alpha" / "0011" / "member.bin", "cached");
    write_text(pack, "{\"id\":\"EchoCombat\"}");
    write_text(new_root / "maps" / "beta.kfclvl", "beta map, newer");
    const fs::path plugin = scratch / "t12_bundle" / "EchoMapLoader.dll";
    write_text(plugin, "plugin bytes");

    const fs::path checked_root = mutant == "old-root" ? nevr_root / std::wstring(nevr_layout::kOldLoaderRootUnderNevrRoot) : new_root;
    const fs::path relative = checked_root.lexically_relative(nevr_root);
    check(!relative.empty() && *relative.begin() != ".." && !nevr_layout::inside_content_dir(relative.native()),
          "T12 the loader root is under the nevr root and outside its content folder");

    LocalSeams seams;
    seams.process_running = [](std::wstring_view) { return false; };
    seams.dir_writable = [](const fs::path&) { return true; };
    const NevrInstallState before = detect_nevr({}, nevr_root, plugin);
    check(before.legacy.content_root_present, "T12 detect sees the old root inside content\\");
    const InstallPlan plan = plan_install(InstallAction::PluginOnly, {}, before, {}, {}, nevr_root, seams);
    bool planned = false;
    for (const PlanItem& item : plan.items) planned |= item.kind == PlanKind::Move && item.from == old_root && item.to == new_root;
    check(planned, "T12 the plan shows the move out of content\\ before it runs");

    if (mutant != "no-migrate") {
        const InstallOutcome out = run_install(InstallAction::PluginOnly, {}, {}, {}, nevr_root, plugin, seams);
        check(out.status.ok(), "T12 the plugin step runs: " + (out.status.ok() ? std::string() : first_message(out.status.diagnostics())));
    }
    std::error_code ec;
    check(!fs::exists(old_root, ec), "T12 the old root inside content\\ is gone, so nevr no longer refuses the packs beside it");
    check(read_all(pack) == "{\"id\":\"EchoCombat\"}", "T12 the real content pack beside it is untouched");
    check(read_all(new_root / "maps" / "alpha.kfclvl") == "alpha map" && read_all(new_root / "maps" / "beta.kfclvl") == "beta map, newer",
          "T12 the maps moved with their bytes, and the map already in the new root stays");
    bool older_kept = false;
    for (fs::recursive_directory_iterator it(new_root / "backup", ec), end; !ec && it != end; it.increment(ec)) {
        older_kept |= it->path().filename() == "beta.kfclvl" && read_all(it->path()) == "beta map, older";
    }
    check(older_kept, "T12 a map that differs from one already in the new root is kept in the backup folder, never deleted");
    check(read_all(new_root / "index.json") == "{\"maps\":[]}" && read_all(new_root / "EchoMapLoader.log") == "old log",
          "T12 the index and the log keep their names in the new root");
    check(!fs::exists(new_root / "cache" / "alpha" / "0011" / "member.bin", ec), "T12 the cache is not carried over (it is rebuilt)");
    check(!detect_nevr({}, nevr_root, plugin).legacy.content_root_present, "T12 detect no longer sees an old root");

    if (mutant != "no-migrate") {
        const InstallOutcome again = run_install(InstallAction::PluginOnly, {}, {}, {}, nevr_root, plugin, seams);
        check(again.status.ok() && read_all(new_root / "maps" / "alpha.kfclvl") == "alpha map" && !fs::exists(old_root, ec),
              "T12 a second run changes nothing");
    }
}

}  // namespace

int main(int argc, char** argv) {
    const std::string_view mutant = argc == 3 && std::strcmp(argv[1], "--mutant") == 0 ? argv[2] : "";
    const bool game_root_only = mutant == "game-root-only";
    _putenv_s(std::string(kNoNetworkEnvVar).c_str(), "1");
    auto guarded = wininet_fetch(kManifestUrl, 1024, false, {});
    check(!guarded.ok() && first_message(guarded.diagnostics()).find("disabled for tests") != std::string::npos,
          "the real fetch refuses every request in this test process");

    echo::test::ScratchDir scratch("nevr_trust");
    const fs::path source = ECHO_SOURCE_DIR;
    t5_minisign(source / "tests" / "data" / "nevr");
    t6_policy(scratch.path());
    t7_package(scratch.path());
    t8_authenticode(scratch.path());
    t9_compat(source);
    t10_latest(scratch.path());
    t11_detect_game_forms(scratch.path(), game_root_only);
    t12_loader_root_outside_content(scratch.path(), mutant);

    std::cout << "nevr_trust_tests: " << g_passed << " passed, " << g_failed << " failures" << std::endl;
    return g_failed == 0 ? 0 : 1;
}
