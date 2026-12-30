#include <echo/foundation/primitives.hpp>
#include <echo/publish/upload.hpp>

#include <windows.h>
#include <bcrypt.h>

#include <algorithm>
#include <cctype>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <yyjson.h>
#include <echo/foundation/work_counters.hpp>

#include "publish_internal.hpp"

// The mirror engine (CDN_UPLOAD_DESIGN Rev 2a §4.2): blobs first, each confirmed, then the gate, the serial copies and
// the manifest last. Resume is a re-run: everything is recomputed from the folder and one bucket listing.
namespace echo::publish {

namespace {
std::function<void(std::string_view, std::string_view)>& test_hook_slot() {
    static std::function<void(std::string_view, std::string_view)> hook;
    return hook;
}
std::function<void(std::string_view, std::vector<u8>&)>& guild_commit_hook_slot() {
    static std::function<void(std::string_view, std::vector<u8>&)> hook;
    return hook;
}
}  // namespace

namespace detail {

// Tests only; the test declares it. Called with ("hashed", sha256) after a blob's hash pass and before its send, and
// with ("commit", "") just before the manifest PUT.
void set_upload_test_hook(std::function<void(std::string_view stage, std::string_view subject)> hook) {
    test_hook_slot() = std::move(hook);
}

// Tests only: rewrites a guild's object after check_local_guilds passed it, so a test can show that the closure gate
// refuses on its own what that check would have caught.
void set_guild_commit_test_hook(std::function<void(std::string_view guild, std::vector<u8>& object)> hook) {
    guild_commit_hook_slot() = std::move(hook);
}

// The only place a ClosureProof is made: every blob the manifest reaches is listed with its pinned size or was
// confirmed by this run.
struct UploadGate {
    static std::optional<ClosureProof> mint(const RemoteStore& remote, const std::string& body_sha256, std::span<const BlobRef> closure,
                                            const std::unordered_set<std::string>& present,
                                            const std::unordered_set<std::string>& confirmed) {
        if (!perf::mutant("upload-gate-skip")) {
            for (const BlobRef& b : closure)
                if (!present.count(b.sha256) && !confirmed.count(b.sha256)) return std::nullopt;
        }
        return ClosureProof(body_sha256, &remote, closure.size());
    }
};

}  // namespace detail

using namespace detail;

namespace {

constexpr u64 kRemoteManifestCap = (4u << 20) + 4096;
constexpr std::size_t kChunk = 1u << 20;
constexpr std::string_view kBlobPrefix = "blobs/sha256/";
constexpr std::string_view kImmutable = "public, max-age=31536000, immutable";
constexpr unsigned kMaxParallel = 8;

void guild_commit_hook(std::string_view guild, std::vector<u8>& object) {
    if (const auto& hook = guild_commit_hook_slot()) hook(guild, object);
}

void test_hook(std::string_view stage, std::string_view subject) {
    if (const auto& hook = test_hook_slot()) hook(stage, subject);
}

std::string_view content_type_of(BlobRef::Kind kind) {
    switch (kind) {
    case BlobRef::Kind::Index: return "application/json";
    case BlobRef::Kind::Thumbnail: return "image/png";
    case BlobRef::Kind::Piece: break;
    }
    return "application/octet-stream";
}

class Md5Hasher {
public:
    Md5Hasher() {
        if (BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(&alg_, BCRYPT_MD5_ALGORITHM, nullptr, 0)))
            BCryptCreateHash(alg_, &hash_, nullptr, 0, nullptr, 0, BCRYPT_HASH_REUSABLE_FLAG);
    }
    ~Md5Hasher() {
        if (hash_) BCryptDestroyHash(hash_);
        if (alg_) BCryptCloseAlgorithmProvider(alg_, 0);
    }
    Md5Hasher(const Md5Hasher&) = delete;
    Md5Hasher& operator=(const Md5Hasher&) = delete;
    bool ok() const { return hash_ != nullptr; }
    void update(std::span<const u8> bytes) { BCryptHashData(hash_, const_cast<PUCHAR>(bytes.data()), static_cast<ULONG>(bytes.size()), 0); }
    std::array<u8, 16> finish() {
        std::array<u8, 16> out{};
        BCryptFinishHash(hash_, out.data(), static_cast<ULONG>(out.size()), 0);
        return out;
    }
private:
    BCRYPT_ALG_HANDLE alg_ = nullptr;
    BCRYPT_HASH_HANDLE hash_ = nullptr;
};

struct Digest { Sha256 sha256{}; std::array<u8, 16> md5{}; u64 size = 0; };

std::optional<Digest> digest_bytes(std::span<const u8> bytes) {
    Md5Hasher md5;
    if (!md5.ok()) return std::nullopt;
    md5.update(bytes);
    return Digest{sha256_of(bytes), md5.finish(), bytes.size()};
}

// One sequential read in 1 MiB chunks; nullopt when the file can't be read or `stop` is set.
std::optional<Digest> digest_file(const std::filesystem::path& path, std::vector<u8>& buffer, const std::atomic<bool>& stop) {
    File f(path, L"rb");
    Md5Hasher md5;
    if (!f || !md5.ok()) return std::nullopt;
    Sha256Hasher sha;
    buffer.resize(kChunk);
    Digest d;
    for (;;) {
        if (stop.load()) return std::nullopt;
        const std::size_t got = std::fread(buffer.data(), 1, buffer.size(), f.f);
        if (got == 0) break;
        const std::span<const u8> chunk(buffer.data(), got);
        sha.update(chunk);
        md5.update(chunk);
        d.size += got;
    }
    if (std::ferror(f.f)) return std::nullopt;
    d.sha256 = sha.finish();
    d.md5 = md5.finish();
    return d;
}

// A manifest object as the bucket or the folder holds it; nothing is trusted here, the signature is checked separately.
struct SignedManifest {
    std::vector<u8> object, body;
    std::string sig, body_sha256, channel, expires;
    u64 serial = 0;
};

std::optional<SignedManifest> parse_signed(std::vector<u8> object) {
    SignedManifest m;
    m.object = std::move(object);
    if (!split_signed_object(m.object, &m.sig, &m.body)) return std::nullopt;
    yyjson_doc* doc = yyjson_read(reinterpret_cast<const char*>(m.body.data()), m.body.size(), 0);
    if (!doc) return std::nullopt;
    yyjson_val* root = yyjson_doc_get_root(doc);
    const char* schema = yyjson_get_str(yyjson_obj_get(root, "schema"));
    yyjson_val* serial = yyjson_obj_get(root, "serial");
    const bool ok = schema && std::string_view(schema) == "nevr-maps-manifest" && yyjson_is_uint(serial);
    if (ok) {
        m.serial = yyjson_get_uint(serial);
        if (const char* c = yyjson_get_str(yyjson_obj_get(root, "channel"))) m.channel = c;
        if (const char* e = yyjson_get_str(yyjson_obj_get(root, "expires"))) m.expires = e;
    }
    yyjson_doc_free(doc);
    if (!ok) return std::nullopt;
    m.body_sha256 = hex_of(sha256_of(m.body));
    return m;
}

// The 16-hex key id on a minisig's signature line ("ED" + key id + signature); "" when the text is not one.
std::string signer_key_id(std::string_view sig_text) {
    const auto first = sig_text.find('\n');
    if (first == std::string_view::npos) return {};
    const auto second = sig_text.find('\n', first + 1);
    const auto blob = base64_decode(sig_text.substr(first + 1, second == std::string_view::npos ? std::string_view::npos : second - first - 1));
    if (blob.size() != 74) return {};
    return hex_of(std::span<const u8>(blob.data() + 2, 8));
}

Diagnostic warning(std::string code, std::string message) {
    return Diagnostic{Severity::Warning, std::move(code), std::move(message), {}, std::nullopt};
}

template <class T>
Result<T> local_bad(std::string message, std::string subject = {}) {
    return fail<T>("PUBLISH.REMOTE_LOCAL_BAD", std::move(message), std::move(subject));
}

Status cancelled_status() {
    return fail_status("PUBLISH.REMOTE_CANCELLED", "Stopped. Pieces already sent stay; players still see the previous version.");
}

class Upload {
public:
    explicit Upload(const UploadOptions& o) : o_(o), remote_(*o.remote), source_(*o.source) {}
    Result<UploadReport> run();

private:
    enum class Pass : u8 { Done, Again };

    Status engine();
    Status check_local();
    Result<Pass> pass(bool last);
    Status read_presence();
    Status deep_verify();
    Result<BodyChecks> probe(const BlobRef& b0);
    void upload_pool();
    Status upload_one(const BlobRef& b, std::vector<u8>& buffer);
    Status put_serial(u64 serial, const std::vector<u8>& object);
    Status probe_conditions(std::string_view key, const Body& body);
    Result<Pass> commit(const ClosureProof& proof, const std::optional<std::string>& remote_etag, bool last);
    Result<Pass> commit_without_conditions(const ClosureProof& proof, const std::optional<std::string>& remote_etag, bool last);
    Status check_local_guilds();
    Status commit_guilds(const ClosureProof& proof);
    Body bytes_body(std::span<const u8> bytes, const Digest& d) const;
    void record_failure(Status s);
    void warn_once(std::string code, std::string message);
    void set_phase(UploadPhase p) { phase_.store(static_cast<u8>(p)); }
    void emit_progress();

    const UploadOptions& o_;
    RemoteStore& remote_;
    UploadSource& source_;
    UploadReport report_;
    std::vector<Diagnostic> warnings_;

    SignedManifest local_;
    std::vector<std::pair<std::string, std::vector<u8>>> guild_objects_;   // guild id, the folder's signed object
    std::vector<BlobRef> closure_;
    std::unordered_map<std::string, ListedObject> listed_;   // by sha256
    std::unordered_set<std::string> present_, confirmed_;
    std::vector<BlobRef> missing_;
    BodyChecks checks_;
    bool confirm_on_2xx_ = false;
    std::optional<bool> conditional_writes_;

    std::atomic<bool> cancel_{false}, stop_{false};
    std::atomic<u8> phase_{0};
    std::atomic<u64> blobs_total_{0}, blobs_done_{0}, bytes_total_{0}, bytes_sent_{0};
    std::mutex mutex_;   // report_, confirmed_, first_failure_
    std::optional<Status> first_failure_;
};

Result<UploadReport> Upload::run() {
    std::mutex done_mutex;
    std::condition_variable done_cv;
    bool finished = false;
    Status outcome;
    // The engine runs on its own thread so this (the job) thread can keep polling cancelled() and, on cancel, close
    // every in-flight request: a blocked WinHTTP call returns at once (§4.5).
    std::thread worker([&] {
        Status s = engine();
        std::lock_guard lock(done_mutex);
        outcome = std::move(s);
        finished = true;
        done_cv.notify_one();
    });
    auto last_progress = std::chrono::steady_clock::now();
    {
        std::unique_lock lock(done_mutex);
        while (!finished) {
            done_cv.wait_for(lock, std::chrono::milliseconds(50));
            if (finished) break;
            lock.unlock();
            if (!cancel_.load() && o_.cancelled && o_.cancelled()) {
                cancel_.store(true);
                stop_.store(true);
                remote_.abort_in_flight();
            }
            if (std::chrono::steady_clock::now() - last_progress >= std::chrono::milliseconds(100)) {
                emit_progress();
                last_progress = std::chrono::steady_clock::now();
            }
            lock.lock();
        }
    }
    worker.join();
    if (!outcome.ok()) {
        // Anything that failed after a cancel failed because of it (closed handles, stopped transfers).
        if (cancel_.load()) return carry<UploadReport>(cancelled_status().diagnostics());
        return carry<UploadReport>(outcome.diagnostics());
    }
    set_phase(UploadPhase::Done);
    emit_progress();
    Result<UploadReport> result(std::move(report_));
    for (auto& w : warnings_) result.add(std::move(w));
    return result;
}

void Upload::warn_once(std::string code, std::string message) {
    if (std::none_of(warnings_.begin(), warnings_.end(), [&](const Diagnostic& d) { return d.code == code; }))
        warnings_.push_back(warning(std::move(code), std::move(message)));
}

void Upload::emit_progress() {
    if (!o_.progress) return;
    UploadProgress p;
    p.phase = static_cast<UploadPhase>(phase_.load());
    p.blobs_total = blobs_total_.load();
    p.blobs_done = blobs_done_.load();
    p.bytes_total = bytes_total_.load();
    p.bytes_sent = bytes_sent_.load();
    o_.progress(p);
}

Status Upload::engine() {
    set_phase(UploadPhase::Checking);
    if (o_.blobs_only) remote_.restrict_to_blobs();
    if (auto s = check_local(); !s.ok()) return s;
    for (int attempt = 0;; ++attempt) {
        if (cancel_.load()) return cancelled_status();
        const auto p = pass(attempt > 0);
        if (!p.ok()) return carry_status(p.diagnostics());
        if (p.value() == Pass::Done) return {};
    }
}

// Step 1: the folder's manifest, signature, channel, expiry and closure. No request is sent.
Status Upload::check_local() {
    const std::string manifest_key(o_.blobs_only ? kStagedManifestKey : kSignedManifestKey);
    const auto object = source_.get(manifest_key);
    if (!object.ok()) return carry_status(object.diagnostics());
    if (!object.value())
        return fail_status("PUBLISH.REMOTE_LOCAL_BAD",
                           o_.blobs_only ? "The staging folder has no staged manifest. Stage first." : "The folder has no published manifest. Publish once first.",
                           manifest_key);
    auto parsed = parse_signed(std::move(object.value()->bytes));
    if (!parsed) return fail_status("PUBLISH.REMOTE_LOCAL_BAD", "The folder's manifest is damaged; publish again.", manifest_key);
    local_ = std::move(*parsed);
    const bool skip_verify = perf::mutant("upload-skip-verify-when-waiting") && (o_.blobs_only || o_.public_key_line.empty());
    if (!skip_verify && verify_with(local_.body, local_.sig, o_.public_key_line) != SigResult::Ok)
        return fail_status("PUBLISH.REMOTE_LOCAL_BAD",
                           "The folder's manifest is not signed by this channel's key; publish again from this folder.", manifest_key);
    if (local_.channel != o_.channel)
        return fail_status("PUBLISH.REMOTE_LOCAL_BAD", "The folder holds channel '" + local_.channel + "', not '" + o_.channel + "'.");
    const auto expires = parse_utc_stamp(local_.expires);
    if (!expires || *expires <= o_.now)
        return fail_status("PUBLISH.REMOTE_EXPIRED", "The channel expired (" + local_.expires + "); press Refresh (it re-signs and uploads).");
    if (!o_.blobs_only) {
        const auto kept = source_.get(serial_key(local_.serial));
        if (!kept.ok()) return carry_status(kept.diagnostics());
        if (!kept.value() || kept.value()->bytes != local_.object)
            return fail_status("PUBLISH.REMOTE_LOCAL_BAD", "The folder's kept copy of serial " + std::to_string(local_.serial) +
                                                               " is missing or differs from its manifest; publish again.",
                               serial_key(local_.serial));
        if (auto s = check_local_guilds(); !s.ok()) return s;
    }
    auto closure = manifest_closure(local_.body, [this](std::string_view key) { return source_.get(key); });
    if (!closure.ok()) return carry_status(closure.diagnostics());
    closure_ = std::move(closure.value());
    report_.blobs_in_manifest = closure_.size();
    report_.local_serial = local_.serial;
    return {};
}

// Every guild object in the folder goes up, so an upload never leaves a guild's players on an old list. Each must be this
// serial's channel body for that guild (a removed guild's: with no maps), signed by this channel's key. A guild the caller
// names must be in the folder as that kind.
Status Upload::check_local_guilds() {
    std::vector<std::string> named = o_.guilds;
    named.insert(named.end(), o_.removed_guilds.begin(), o_.removed_guilds.end());
    if (auto s = check_guild_ids(named); !s.ok()) return s;
    struct Wanted { std::string guild; std::optional<bool> removed; };   // nullopt: only in the folder, its own copy says which
    std::vector<Wanted> wanted;
    for (std::size_t i = 0; i < named.size(); ++i) wanted.push_back({named[i], i >= o_.guilds.size()});
    if (!perf::mutant("guild-upload-named-only")) {
        const auto found = source_.guild_ids();
        if (!found.ok()) return carry_status(found.diagnostics());
        for (const std::string& guild : found.value()) {
            if (std::find(named.begin(), named.end(), guild) != named.end()) continue;
            if (!is_valid_guild_id(guild))
                return fail_status("PUBLISH.GUILD", "The folder has guilds/" + guild + "/, which is no guild id nEVR fetches. Move that "
                                                    "folder out of the bucket.", guild);
            wanted.push_back({guild, std::nullopt});
        }
    }
    guild_objects_.clear();
    report_.listed_guilds = report_.removed_guilds = 0;
    for (const Wanted& w : wanted) {
        const std::string key = guild_manifest_key(w.guild);
        const auto object = source_.get(key);
        if (!object.ok()) return carry_status(object.diagnostics());
        std::string sig;
        std::vector<u8> body;
        const bool parsed = object.value() && split_signed_object(object.value()->bytes, &sig, &body);
        const bool removed = w.removed.value_or(parsed && is_removed_guild_object(object.value()->bytes, w.guild));
        const auto expected = removed ? revoked_guild_body(local_.body, w.guild) : guild_body(local_.body, w.guild);
        if (!parsed || !expected || body != *expected || verify_with(body, sig, o_.public_key_line) != SigResult::Ok)
            return fail_status("PUBLISH.REMOTE_LOCAL_BAD", "The folder has no manifest for " + std::string(removed ? "removed " : "") +
                                                               "guild " + w.guild + " at serial " + std::to_string(local_.serial) +
                                                               "; press Publish or Refresh first.", key);
        ++(removed ? report_.removed_guilds : report_.listed_guilds);
        guild_objects_.emplace_back(w.guild, std::move(object.value()->bytes));
    }
    return {};
}

// After the channel manifest: a guild's object is replaced only when it differs, and only if it did not change since read.
Status Upload::commit_guilds(const ClosureProof& proof) {
    for (const auto& [guild, object] : guild_objects_) {
        if (cancel_.load()) return cancelled_status();
        const std::string key = guild_manifest_key(guild);
        const auto hosted = remote_.get(key, kRemoteManifestCap);
        if (!hosted.ok()) return carry_status(hosted.diagnostics());
        if (perf::mutant("guild-upload-skip") || (hosted.value() && hosted.value()->bytes == object)) continue;
        PutCondition condition = hosted.value() ? PutCondition{PutCondition::Kind::IfMatch, hosted.value()->etag}
                                                : PutCondition{PutCondition::Kind::IfAbsent, {}};
        if (conditional_writes_ == false) condition = {};
        std::vector<u8> sent = object;
        guild_commit_hook(guild, sent);
        auto put = remote_.commit_guild_manifest(proof, guild, sent, condition);
        if (put.ok() && put.value().condition_unsupported) {
            conditional_writes_ = false;
            report_.conditional_writes = false;
            put = remote_.commit_guild_manifest(proof, guild, sent, {});
        }
        if (!put.ok()) return carry_status(put.diagnostics());
        if (put.value().precondition_failed)
            return fail_status("PUBLISH.REMOTE_CONFLICT", "Someone else uploaded at the same time; press Upload again.", key);
        if (!put.value().stored) return fail_status("PUBLISH.REMOTE_BUSY", "The host did not store guild " + guild + "'s manifest.", key);
        ++report_.guild_manifests_written;
    }
    return {};
}

// Steps 2 to 7. Again: the manifest moved under the commit (another writer); the caller re-plans once.
Result<Upload::Pass> Upload::pass(bool last) {
    set_phase(UploadPhase::Checking);
    const auto remote_object = remote_.get(kSignedManifestKey, kRemoteManifestCap);
    if (!remote_object.ok()) return carry<Pass>(remote_object.diagnostics());
    std::optional<std::string> remote_etag;
    bool current = false;
    std::optional<u64> remote_serial;
    if (remote_object.value() && o_.blobs_only) {
        // A staged manifest is never compared with or written over the hosted one; Check only names it.
        remote_etag = remote_object.value()->etag;
        if (const auto remote = parse_signed(remote_object.value()->bytes)) {
            remote_serial = remote->serial;
            report_.hosted_expires = remote->expires;
            report_.hosted_key_id = signer_key_id(remote->sig);
        }
    } else if (remote_object.value()) {
        remote_etag = remote_object.value()->etag;
        if (remote_object.value()->bytes == local_.object) {
            current = true;
            remote_serial = local_.serial;
            report_.hosted_expires = local_.expires;
            report_.hosted_key_id = signer_key_id(local_.sig);
        } else {
            const auto remote = parse_signed(remote_object.value()->bytes);
            if (!remote)
                return fail<Pass>("PUBLISH.REMOTE_NETWORK",
                                  "The host answered with something that isn't S3 (a proxy or a sign-in page?).", std::string(kSignedManifestKey));
            // The hosted manifest must be one this folder signed: a serial we hold, with the same body.
            bool ancestor = false;
            if (remote->serial <= local_.serial) {
                const auto kept = source_.get(serial_key(remote->serial));
                if (!kept.ok()) return carry<Pass>(kept.diagnostics());
                std::string kept_sig;
                std::vector<u8> kept_body;
                ancestor = kept.value() && split_signed_object(kept.value()->bytes, &kept_sig, &kept_body) && kept_body == remote->body;
            }
            if (!ancestor)
                return fail<Pass>("PUBLISH.REMOTE_DIVERGED",
                                  "The hosted bucket has a manifest this folder never made (serial " + std::to_string(remote->serial) +
                                      "; another computer or folder?). Upload from that folder.");
            remote_serial = remote->serial;
            report_.hosted_expires = remote->expires;
            report_.hosted_key_id = signer_key_id(remote->sig);
        }
    }
    report_.remote_serial_before = remote_serial;
    report_.remote_was_current = current;

    set_phase(UploadPhase::Listing);
    if (auto s = read_presence(); !s.ok()) return carry<Pass>(s.diagnostics());
    if (o_.deep) {
        if (auto s = deep_verify(); !s.ok()) return carry<Pass>(s.diagnostics());
    }
    missing_.clear();
    for (const BlobRef& b : closure_)
        if (!present_.count(b.sha256)) missing_.push_back(b);
    report_.already_there = closure_.size() - missing_.size();
    report_.to_upload = missing_.size();
    if (report_.unverified > 0)
        warn_once("PUBLISH.REMOTE_UNVERIFIED",
                  std::to_string(report_.unverified) + " pieces couldn't be checked; they weren't counted as fine.");
    if (o_.plan_only) return Pass::Done;

    if (!missing_.empty()) {
        set_phase(UploadPhase::Uploading);
        std::sort(missing_.begin(), missing_.end(), [](const BlobRef& a, const BlobRef& b) {
            return a.size != b.size ? a.size > b.size : a.sha256 < b.sha256;
        });
        u64 bytes = 0;
        for (const BlobRef& b : missing_) bytes += b.size;
        blobs_total_.store(missing_.size());
        bytes_total_.store(bytes);
        confirm_on_2xx_ = perf::mutant("upload-confirm-on-2xx");
        if (!confirm_on_2xx_ && !report_.body_checks) {
            const auto checks = probe(missing_.back());
            if (!checks.ok()) return carry<Pass>(checks.diagnostics());
            checks_ = checks.value();
            report_.body_checks = checks_;
            if (!checks_.content_md5 && !checks_.checksum_sha256)
                warn_once("PUBLISH.REMOTE_NO_CHECKSUM", "This host doesn't check the bytes it receives, so pieces were checked "
                                                        "by size only. Run Check hosted bucket after uploading.");
        }
        upload_pool();
    }
    if (cancel_.load()) return carry<Pass>(cancelled_status().diagnostics());

    set_phase(UploadPhase::Confirming);
    if (o_.blobs_only && !perf::mutant("blobs-only-commits")) {
        for (const BlobRef& b : closure_) {
            if (present_.count(b.sha256) || confirmed_.count(b.sha256)) continue;
            if (first_failure_) return carry<Pass>(first_failure_->diagnostics());
            return fail<Pass>("PUBLISH.REMOTE_BUSY", "A piece is not confirmed in the bucket; press Upload pieces again.", b.sha256);
        }
        return Pass::Done;
    }
    const auto proof = UploadGate::mint(remote_, local_.body_sha256, closure_, present_, confirmed_);
    if (!proof) {
        if (first_failure_) return carry<Pass>(first_failure_->diagnostics());
        return fail<Pass>("PUBLISH.MANIFEST_UNGATED", "A piece the manifest reaches is not confirmed in the bucket; the manifest was not written.");
    }
    if (!current || !guild_objects_.empty()) set_phase(UploadPhase::Manifest);
    if (!current) {
        for (u64 s = remote_serial ? *remote_serial + 1 : 1; s <= local_.serial; ++s) {
            if (cancel_.load()) return carry<Pass>(cancelled_status().diagnostics());
            const auto copy = source_.get(serial_key(s));
            if (!copy.ok()) return carry<Pass>(copy.diagnostics());
            if (!copy.value()) continue;   // only the newest copy is required (step 1 checked it)
            if (auto st = put_serial(s, copy.value()->bytes); !st.ok()) return carry<Pass>(st.diagnostics());
        }
        if (cancel_.load()) return carry<Pass>(cancelled_status().diagnostics());
        test_hook("commit", {});
        const auto committed = commit(*proof, remote_etag, last);
        if (!committed.ok() || committed.value() == Pass::Again) return committed;
    }
    if (auto s = commit_guilds(*proof); !s.ok()) return carry<Pass>(s.diagnostics());
    return Pass::Done;
}

// Step 3: one listing of blobs/sha256/. Present = listed with the pinned size.
Status Upload::read_presence() {
    listed_.clear();
    present_.clear();
    std::optional<std::string> after;
    do {
        if (cancel_.load()) return cancelled_status();
        auto page = remote_.list(kBlobPrefix, after);
        if (!page.ok()) return carry_status(page.diagnostics());
        for (ListedObject& object : page.value().objects) {
            if (!object.key.starts_with(kBlobPrefix)) continue;
            std::string sha = object.key.substr(kBlobPrefix.size());
            listed_[std::move(sha)] = std::move(object);
        }
        after = std::move(page.value().next);
    } while (after);
    for (const BlobRef& b : closure_) {
        const auto it = listed_.find(b.sha256);
        if (it != listed_.end() && it->second.size == b.size) present_.insert(b.sha256);
    }
    return {};
}

// Check and Repair: a present object is verified by an ETag equal to the folder file's MD5, else fetched and
// re-hashed (content addressing makes the name the proof). Wrong bytes are damaged and leave Present.
Status Upload::deep_verify() {
    std::vector<u8> buffer;
    std::vector<std::string> damaged;
    for (const BlobRef& b : closure_) {
        if (!present_.count(b.sha256)) continue;
        if (cancel_.load()) return cancelled_status();
        std::string etag = listed_.at(b.sha256).etag;
        std::transform(etag.begin(), etag.end(), etag.begin(), [](char c) { return static_cast<char>(std::tolower(static_cast<unsigned char>(c))); });
        if (const auto file = source_.blob_file(b.sha256)) {
            const auto d = digest_file(*file, buffer, stop_);
            if (d && d->size == b.size && hex_of(d->sha256) == b.sha256 && hex_of(d->md5) == etag) continue;
        }
        const auto object = remote_.get(blob_key(b.sha256), b.size);
        if (!object.ok() || !object.value()) {
            if (cancel_.load()) return cancelled_status();
            ++report_.unverified;
            continue;
        }
        if (object.value()->bytes.size() != b.size || hex_of(sha256_of(object.value()->bytes)) != b.sha256) damaged.push_back(b.sha256);
    }
    for (const auto& sha : damaged) present_.erase(sha);
    report_.damaged = damaged.size();
    return {};
}

Body Upload::bytes_body(std::span<const u8> bytes, const Digest& d) const {
    Body body;
    body.bytes = bytes;
    body.sha256_hex = hex_of(d.sha256);
    body.md5 = d.md5;
    return body;
}

// Step 4a: which body checksums this host validates, found with the smallest new blob's real bytes and a wrong
// checksum. A host that ignores the lie stores exactly what the real PUT would.
Result<BodyChecks> Upload::probe(const BlobRef& b0) {
    const auto file = source_.blob_file(b0.sha256);
    if (!file) return local_bad<BodyChecks>("The folder's copy of a piece is missing; publish again.", b0.sha256);
    std::vector<u8> buffer;
    const auto d = digest_file(*file, buffer, stop_);
    if (!d) {
        if (stop_.load()) return carry<BodyChecks>(cancelled_status().diagnostics());
        return local_bad<BodyChecks>("The folder's copy of a piece can't be read; publish again.", b0.sha256);
    }
    if (d->size != b0.size || hex_of(d->sha256) != b0.sha256)
        return local_bad<BodyChecks>("The folder's copy of a piece is damaged (its bytes don't match its name); publish again.", b0.sha256);
    Body body;
    body.file = *file;
    body.size = b0.size;
    body.sha256_hex = b0.sha256;
    body.md5 = d->md5;
    const std::string key = blob_key(b0.sha256);
    const Transfer transfer{nullptr, &stop_};
    BodyChecks checks;

    Body wrong_md5 = body;
    wrong_md5.md5[0] ^= 1;
    const auto md5_answer = remote_.put(key, wrong_md5, content_type_of(b0.kind), kImmutable, {}, transfer);
    if (!md5_answer.ok()) return carry<BodyChecks>(md5_answer.diagnostics());
    if (md5_answer.value().checksum_rejected) checks.content_md5 = true;
    else if (!md5_answer.value().stored)
        return fail<BodyChecks>("PUBLISH.REMOTE_BUSY", "The host gave an answer the body-check probe doesn't know.", key);

    Body wrong_sha = body;
    wrong_sha.checksum_sha256 = d->sha256;
    (*wrong_sha.checksum_sha256)[0] ^= 1;
    const auto sha_answer = remote_.put(key, wrong_sha, content_type_of(b0.kind), kImmutable, {}, transfer);
    if (!sha_answer.ok()) return carry<BodyChecks>(sha_answer.diagnostics());
    if (sha_answer.value().checksum_rejected) checks.checksum_sha256 = true;
    else if (!sha_answer.value().stored && !sha_answer.value().checksum_unsupported)
        return fail<BodyChecks>("PUBLISH.REMOTE_BUSY", "The host gave an answer the body-check probe doesn't know.", key);
    return checks;
}

void Upload::record_failure(Status s) {
    std::lock_guard lock(mutex_);
    if (!first_failure_) first_failure_ = std::move(s);
    stop_.store(true);   // no new blob starts, and the sends in flight stop at their next chunk
}

void Upload::upload_pool() {
    std::atomic<std::size_t> next{0};
    const unsigned workers = std::min<unsigned>(std::clamp(o_.parallel, 1u, kMaxParallel), static_cast<unsigned>(missing_.size()));
    std::vector<std::thread> pool;
    pool.reserve(workers);
    for (unsigned w = 0; w < workers; ++w) {
        pool.emplace_back([&] {
            std::vector<u8> buffer;
            for (;;) {
                if (stop_.load()) return;
                const std::size_t i = next.fetch_add(1);
                if (i >= missing_.size()) return;
                if (auto s = upload_one(missing_[i], buffer); !s.ok()) record_failure(std::move(s));
            }
        });
    }
    for (auto& t : pool) t.join();
}

// One blob: hash pass, then the send pass. A digest the server refuses is re-hashed and sent once more.
Status Upload::upload_one(const BlobRef& b, std::vector<u8>& buffer) {
    const auto file = source_.blob_file(b.sha256);
    if (!file) return fail_status("PUBLISH.REMOTE_LOCAL_BAD", "The folder's copy of a piece is missing; publish again.", b.sha256);
    const std::string key = blob_key(b.sha256);
    for (int attempt = 0; attempt < 2; ++attempt) {
        const auto d = digest_file(*file, buffer, stop_);
        if (!d && stop_.load()) return cancelled_status();
        if (!d || d->size != b.size || hex_of(d->sha256) != b.sha256) {
            if (attempt > 0)
                return fail_status("PUBLISH.REMOTE_DIGEST", "A piece changed while uploading or was damaged in transit.", b.sha256);
            return fail_status("PUBLISH.REMOTE_LOCAL_BAD", "The folder's copy of a piece is missing or damaged; publish again.", b.sha256);
        }
        test_hook("hashed", b.sha256);
        Body body;
        body.file = *file;
        body.size = b.size;
        body.sha256_hex = b.sha256;
        body.md5 = d->md5;
        if (checks_.checksum_sha256) body.checksum_sha256 = d->sha256;
        const auto put = remote_.put(key, body, content_type_of(b.kind), kImmutable, {}, Transfer{&bytes_sent_, &stop_});
        if (!put.ok()) return carry_status(put.diagnostics());
        if (put.value().checksum_rejected) continue;
        if (!put.value().stored) return fail_status("PUBLISH.REMOTE_BUSY", "The host did not store a piece.", b.sha256);
        // Confirmed: the server accepted a checksum it validates. Only a host that validates neither falls back to size.
        if (!confirm_on_2xx_ && !checks_.content_md5 && !checks_.checksum_sha256) {
            const auto head = remote_.head(key);
            if (!head.ok()) return carry_status(head.diagnostics());
            if (!head.value() || head.value()->size != b.size)
                return fail_status("PUBLISH.REMOTE_DIGEST", "A piece arrived with the wrong size.", b.sha256);
        }
        std::lock_guard lock(mutex_);
        confirmed_.insert(b.sha256);
        ++report_.uploaded;
        report_.uploaded_bytes += b.size;
        report_.uploaded_keys.push_back(key);
        blobs_done_.fetch_add(1);
        return {};
    }
    return fail_status("PUBLISH.REMOTE_DIGEST", "A piece changed while uploading or was damaged in transit.", b.sha256);
}

// Step 6: a write-once serial copy. Its first PUT also probes whether the host honours conditions (§4.2 table).
Status Upload::put_serial(u64 serial, const std::vector<u8>& object) {
    const std::string key = serial_key(serial);
    const auto d = digest_bytes(object);
    if (!d) return fail_status("PUBLISH.REMOTE_BODY", "Windows could not hash a serial copy.", key);
    const Body body = bytes_body(object, *d);
    const auto same_as_ours = [&]() -> Status {
        const auto there = remote_.get(key, kRemoteManifestCap);
        if (!there.ok()) return carry_status(there.diagnostics());
        if (!there.value()) return fail_status("PUBLISH.REMOTE_BUSY", "The host refused a serial copy that isn't there.", key);
        if (there.value()->bytes != object)
            return fail_status("PUBLISH.REMOTE_DIVERGED",
                               "The hosted bucket has a serial copy this folder never made (another computer or folder?). Upload from that folder.", key);
        return {};
    };
    const auto first = remote_.put(key, body, "application/octet-stream", kImmutable, {PutCondition::Kind::IfAbsent, {}}, {});
    if (!first.ok()) return carry_status(first.diagnostics());
    if (first.value().condition_unsupported) {
        conditional_writes_ = false;
        report_.conditional_writes = false;
        const auto there = remote_.get(key, kRemoteManifestCap);
        if (!there.ok()) return carry_status(there.diagnostics());
        if (there.value()) return same_as_ours();
        const auto plain = remote_.put(key, body, "application/octet-stream", kImmutable, {}, {});
        if (!plain.ok()) return carry_status(plain.diagnostics());
        if (!plain.value().stored) return fail_status("PUBLISH.REMOTE_BUSY", "The host did not store a serial copy.", key);
        return {};
    }
    if (first.value().precondition_failed) {
        if (auto s = same_as_ours(); !s.ok()) return s;   // a resumed run: equal bytes are already there
    } else if (!first.value().stored) {
        return fail_status("PUBLISH.REMOTE_BUSY", "The host did not store a serial copy.", key);
    }
    if (!conditional_writes_.has_value()) return probe_conditions(key, body);
    return {};
}

// Both repeats send identical bytes to a write-once object, so a host that ignores conditions changes nothing.
Status Upload::probe_conditions(std::string_view key, const Body& body) {
    const auto again = remote_.put(key, body, "application/octet-stream", kImmutable, {PutCondition::Kind::IfAbsent, {}}, {});
    if (!again.ok()) return carry_status(again.diagnostics());
    const auto wrong = remote_.put(key, body, "application/octet-stream", kImmutable,
                                   {PutCondition::Kind::IfMatch, "00000000000000000000000000000000"}, {});
    if (!wrong.ok()) return carry_status(wrong.diagnostics());
    conditional_writes_ = again.value().precondition_failed && wrong.value().precondition_failed;
    report_.conditional_writes = conditional_writes_;
    return {};
}

// Step 7: the manifest, last, as a compare-and-swap against the manifest read in step 2.
Result<Upload::Pass> Upload::commit(const ClosureProof& proof, const std::optional<std::string>& remote_etag, bool last) {
    if (conditional_writes_ == false) return commit_without_conditions(proof, remote_etag, last);
    const PutCondition condition = remote_etag ? PutCondition{PutCondition::Kind::IfMatch, *remote_etag}
                                               : PutCondition{PutCondition::Kind::IfAbsent, {}};
    const auto put = remote_.commit_manifest(proof, local_.object, condition);
    if (!put.ok()) return carry<Pass>(put.diagnostics());
    if (put.value().condition_unsupported) {
        conditional_writes_ = false;
        report_.conditional_writes = false;
        return commit_without_conditions(proof, remote_etag, last);
    }
    if (put.value().precondition_failed) {
        if (last) return fail<Pass>("PUBLISH.REMOTE_CONFLICT", "Someone else uploaded at the same time; press Upload again.");
        return Pass::Again;
    }
    if (!put.value().stored) return fail<Pass>("PUBLISH.REMOTE_BUSY", "The host did not store the manifest.", std::string(kSignedManifestKey));
    report_.manifest_written = true;
    report_.hosted_expires = local_.expires;
    return Pass::Done;
}

// A host that ignores or rejects conditions: re-read just before the PUT, write with no condition, read it back.
Result<Upload::Pass> Upload::commit_without_conditions(const ClosureProof& proof, const std::optional<std::string>& remote_etag, bool last) {
    const auto conflict = [&]() -> Result<Pass> {
        if (last) return fail<Pass>("PUBLISH.REMOTE_CONFLICT", "Someone else uploaded at the same time; press Upload again.");
        return Pass::Again;
    };
    const auto before = remote_.get(kSignedManifestKey, kRemoteManifestCap);
    if (!before.ok()) return carry<Pass>(before.diagnostics());
    const std::optional<std::string> etag_now = before.value() ? std::optional<std::string>(before.value()->etag) : std::nullopt;
    if (etag_now != remote_etag) return conflict();
    const auto put = remote_.commit_manifest(proof, local_.object, {});
    if (!put.ok()) return carry<Pass>(put.diagnostics());
    if (!put.value().stored) return fail<Pass>("PUBLISH.REMOTE_BUSY", "The host did not store the manifest.", std::string(kSignedManifestKey));
    const auto after = remote_.get(kSignedManifestKey, kRemoteManifestCap);
    if (!after.ok()) return carry<Pass>(after.diagnostics());
    if (!after.value() || after.value()->bytes != local_.object)
        return fail<Pass>("PUBLISH.REMOTE_CONFLICT", "Someone else uploaded at the same time; press Upload again.");
    warn_once("PUBLISH.REMOTE_NO_CAS", "This host can't stop two computers uploading at once; upload from one computer.");
    report_.manifest_written = true;
    report_.hosted_expires = local_.expires;
    return Pass::Done;
}

class FolderSource final : public UploadSource {
public:
    explicit FolderSource(std::filesystem::path dir) : dir_(std::move(dir)), store_(dir_store(dir_)) {}
    Result<std::optional<StoredObject>> get(std::string_view key) override { return store_->get(key); }
    std::optional<std::filesystem::path> blob_file(std::string_view sha256_hex) override {
        std::filesystem::path p = dir_ / "blobs" / "sha256" / std::string(sha256_hex);
        std::error_code ec;
        if (!std::filesystem::is_regular_file(p, ec)) return std::nullopt;
        return p;
    }
    Result<std::vector<std::string>> guild_ids() override { return store_->guild_ids(); }
private:
    std::filesystem::path dir_;
    std::unique_ptr<BlobStore> store_;
};

// The dry run's view: manifests and indexes from the overlay, pieces from the folder when they are there.
class StoreSource final : public UploadSource {
public:
    StoreSource(BlobStore& store, std::filesystem::path dir) : store_(store), folder_(std::move(dir)) {}
    Result<std::optional<StoredObject>> get(std::string_view key) override { return store_.get(key); }
    std::optional<std::filesystem::path> blob_file(std::string_view sha256_hex) override { return folder_.blob_file(sha256_hex); }
    Result<std::vector<std::string>> guild_ids() override { return store_.guild_ids(); }
private:
    BlobStore& store_;
    FolderSource folder_;
};

}  // namespace

std::unique_ptr<UploadSource> folder_source(const std::filesystem::path& channel_dir) { return std::make_unique<FolderSource>(channel_dir); }

std::unique_ptr<UploadSource> store_source(BlobStore& store, const std::filesystem::path& channel_dir) {
    return std::make_unique<StoreSource>(store, channel_dir);
}

Status seal_staging_channel(const std::filesystem::path& channel_dir, std::string_view staging_public_line) {
    const std::filesystem::path maps = channel_dir / "v1" / "maps";
    const std::filesystem::path published = maps / "manifest.signed", staged = maps / "manifest.staged";
    std::error_code ec;
    const u64 size = std::filesystem::file_size(published, ec);
    std::vector<u8> object;
    if (ec || size > kRemoteManifestCap || !read_range(published, 0, size, &object))
        return fail_status("PUBLISH.STAGING", "The staging folder has no manifest to seal; stage again.", echo::path_utf8(published));
    const auto parsed = parse_signed(std::move(object));
    if (!parsed || verify_with(parsed->body, parsed->sig, staging_public_line) != SigResult::Ok)
        return fail_status("PUBLISH.STAGING", "Only a manifest signed by the staging key is sealed; this folder's is not.", echo::path_utf8(published));
    const std::string pub_text = "untrusted comment: staging key; nothing trusts it\n" + std::string(staging_public_line) + "\n";
    {
        File f(channel_dir / kStagingPublicKeyFile, L"wb");
        if (!f || std::fwrite(pub_text.data(), 1, pub_text.size(), f.f) != pub_text.size())
            return fail_status("PUBLISH.STAGING", "The staging key's public line could not be written.", echo::path_utf8(channel_dir));
    }
    // The mutant keeps the standard name beside the staged one, which is the hole this function closes (audit F1).
    const bool moved = perf::mutant("staging-keeps-name") ? CopyFileW(published.c_str(), staged.c_str(), FALSE) != 0
                                                          : MoveFileExW(published.c_str(), staged.c_str(), MOVEFILE_REPLACE_EXISTING) != 0;
    if (!moved)
        return fail_status("PUBLISH.STAGING", "The staged manifest could not be renamed (error " + std::to_string(GetLastError()) + ").",
                           echo::path_utf8(published));
    return {};
}

Result<UploadReport> upload_channel(const UploadOptions& options) {
    if (!options.remote || !options.source) return fail<UploadReport>("PUBLISH.ARGS", "The upload needs a bucket and a folder.");
    return Upload(options).run();
}

}  // namespace echo::publish
