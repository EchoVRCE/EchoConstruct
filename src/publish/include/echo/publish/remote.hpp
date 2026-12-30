#pragma once
#include <array>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#include <echo/publish/publish.hpp>

// The hosted-bucket seam (CDN_UPLOAD_DESIGN Rev 2a §5.1). Keys are channel-relative: blobs/sha256/<hex>,
// v1/maps/manifests/<n>.signed, v1/maps/manifest.signed, guilds/<id>/manifest.
namespace echo::publish {

namespace detail { struct UploadGate; }
struct S3Credentials;

struct RemoteHead { u64 size = 0; std::string etag; };                     // etag without quotes
struct ListedObject { std::string key; u64 size = 0; std::string etag; };  // key channel-relative
struct RemoteListing { std::vector<ListedObject> objects; std::optional<std::string> next; };
struct PutCondition { enum class Kind : u8 { None, IfAbsent, IfMatch } kind = Kind::None; std::string etag; };

// Rev 2a (ruling 1): the body checksums this host validates, as the run's host probe found them. A blob is Confirmed
// only when the server accepted a PUT carrying a checksum it validates; with neither, size is the last resort and
// the run says so (Warning PUBLISH.REMOTE_NO_CHECKSUM).
struct BodyChecks { bool content_md5 = false; bool checksum_sha256 = false; };

struct Body {                       // exactly one of bytes / file
    std::span<const u8> bytes;
    std::filesystem::path file; u64 offset = 0, size = 0;
    std::string sha256_hex;         // of the body; sent as x-amz-content-sha256
    std::array<u8, 16> md5{};       // sent as Content-MD5 on every PUT (all zero is refused, no request sent)
    // Sent as x-amz-checksum-sha256 (base64) when set: only when the probe found the host validates it, or by the
    // probe itself. Separate from sha256_hex so the probe can send a wrong checksum over correct bytes.
    std::optional<std::array<u8, 32>> checksum_sha256;
};
// No multipart (D9: pieces are at most 128 MiB). Were it ever added, every UploadPart carries Content-MD5 the same way.

struct PutOutcome { bool stored = false; bool precondition_failed = false; bool condition_unsupported = false;
                   bool server_side_encrypted = false; std::string etag;   // etag unquoted
                   // Rev 2a: the server refused the body's digest (BadDigest, InvalidDigest, XAmzContentSHA256Mismatch,
                   // a checksum mismatch). Nothing was stored. The store never retries it; the engine re-hashes once.
                   bool checksum_rejected = false;
                   // Rev 2a: a 400/501 naming x-amz-checksum-sha256 (InvalidArgument, NotImplemented): the host can't take it.
                   bool checksum_unsupported = false; };
struct Transfer { std::atomic<u64>* sent = nullptr; const std::atomic<bool>* cancel = nullptr; };

class RemoteStore;

class ClosureProof {                // minted only by upload.cpp's gate (friend)
public:
    const std::string& body_sha256() const { return body_sha256_; }
private:
    friend struct detail::UploadGate;
    friend class RemoteStore;       // commit_manifest compares remote_ with itself
    ClosureProof(std::string body_sha256, const void* remote, u64 blobs);
    std::string body_sha256_; const void* remote_ = nullptr; u64 blobs_ = 0;
};

class RemoteStore {
public:
    virtual ~RemoteStore() = default;
    virtual std::string describe() const = 0;   // "S3 bucket maps at https://x (prefix cdn/main/)"; no secrets
    virtual Result<std::optional<RemoteHead>>   head(std::string_view key) = 0;
    virtual Result<std::optional<StoredObject>> get(std::string_view key, u64 cap) = 0;  // > cap: REMOTE_NETWORK
    // 403 → PUBLISH.REMOTE_NO_LIST (Rev 2, M1: no HEAD fallback). ETags XML-unescaped, quotes stripped.
    virtual Result<RemoteListing> list(std::string_view prefix, const std::optional<std::string>& after) = 0;
    // Thread-safe; closes every in-flight request/connect handle so blocked calls return at once (Rev 2, M3).
    virtual void abort_in_flight() noexcept = 0;
    // Non-virtual. Refuses (no request sent) any key except blobs/sha256/<64 hex> and v1/maps/manifests/<digits>.signed,
    // and any body without its checksums (PUBLISH.REMOTE_BODY: not exactly one of bytes/file, sha256_hex not 64
    // lowercase hex, md5 all zero).
    Result<PutOutcome> put(std::string_view key, const Body&, std::string_view content_type, std::string_view cache_control,
                           const PutCondition&, const Transfer&);
    // Non-virtual. The only way to write v1/maps/manifest.signed: proof.remote_ == this and proof.body_sha256() ==
    // sha256 of the body part of signed_object, else MANIFEST_UNGATED with no request sent. Sends Content-MD5 (never
    // x-amz-checksum-sha256), application/octet-stream, Cache-Control no-cache.
    Result<PutOutcome> commit_manifest(const ClosureProof&, std::span<const u8> signed_object, const PutCondition&);
    // Non-virtual. The only way to write guilds/<guild>/manifest: as commit_manifest, with the proof's body being the
    // channel body that signed_object's body was made from for this guild (channel_body_of), else MANIFEST_UNGATED.
    // A removed guild's object (lists_no_maps) reaches no blob and needs only a proof made for this bucket.
    Result<PutOutcome> commit_guild_manifest(const ClosureProof&, std::string_view guild, std::span<const u8> signed_object,
                                             const PutCondition&);
    // Rev 3a (R3.9.3): one-way. After it, put() refuses every key but blobs/sha256/<64 hex> and commit_manifest always
    // refuses (PUBLISH.REMOTE_BLOBS_ONLY, no request sent). The blobs-only upload calls it before anything else.
    void restrict_to_blobs() noexcept;
protected:
    virtual Result<PutOutcome> do_put(std::string_view key, const Body&, std::string_view content_type,
                                      std::string_view cache_control, const PutCondition&, const Transfer&) = 0;
private:
    Result<PutOutcome> put_manifest_object(std::string_view key, std::span<const u8> signed_object, const PutCondition&);
    std::atomic<bool> blobs_only_{false};
};

struct S3Settings {
    std::string endpoint, region, bucket;
    // prefix: "" or one or more segments, each [a-z0-9_-]+ optionally joined by single inner dots ([a-z0-9_-]+(\.[a-z0-9_-]+)*),
    // each followed by '/'; no empty, "." or ".." segment (Rev 2, m1). Entered without the final '/', it is normalized.
    std::string prefix;
    enum class Addressing : u8 { Auto, Path, Virtual } addressing = Addressing::Auto;
};
Status validate(const S3Settings&);                  // REMOTE_SETTINGS
struct S3Hooks {                                   // tests only
    std::chrono::seconds clock_offset{0};
    std::optional<std::pair<std::string, u16>> connect_to;   // socket target; Host header and signature unchanged (UP-VHOST)
};
Result<std::unique_ptr<RemoteStore>> s3_remote(const S3Settings&, std::string_view channel, S3Credentials, const S3Hooks& = {});

}  // namespace echo::publish
