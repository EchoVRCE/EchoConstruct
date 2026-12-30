#pragma once
#include <chrono>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>
#include <echo/publish/publish.hpp>
#include <echo/publish/remote.hpp>

// The mirror engine: the folder's current channel to a RemoteStore, blobs first, manifest last (CDN_UPLOAD_DESIGN §4.2, §5.4).
namespace echo::publish {

struct BlobRef { std::string sha256; u64 size = 0; enum class Kind : u8 { Piece, Index, Thumbnail } kind{}; };
using SmallGet = std::function<Result<std::optional<StoredObject>>(std::string_view key)>;
// verify_channel's walk as data: thumbnails, indexes, every members[].pieces[]; deduplicated, first-seen order.
Result<std::vector<BlobRef>> manifest_closure(std::span<const u8> manifest_body, const SmallGet& get);

class UploadSource {
public:
    virtual ~UploadSource() = default;
    virtual Result<std::optional<StoredObject>> get(std::string_view key) = 0;                // manifests, indexes
    virtual std::optional<std::filesystem::path> blob_file(std::string_view sha256_hex) = 0;   // nullopt: not local
    virtual Result<std::vector<std::string>> guild_ids() = 0;   // as BlobStore::guild_ids
};
std::unique_ptr<UploadSource> folder_source(const std::filesystem::path& channel_dir);
std::unique_ptr<UploadSource> store_source(BlobStore&, const std::filesystem::path& channel_dir);   // dry run
std::unique_ptr<BlobStore> overlay_store(BlobStore& base);   // writes in memory (pieces: size only); etag = sha256 hex like DirStore

// Rev 3a (R3.9.3, audit F1): a staging folder holds its manifest only under kStagedManifestKey, which the blobs-only mode
// reads and the normal mode never does, so neither the editor nor `ec_publish upload` can put it on a real channel.
inline constexpr std::string_view kStagedManifestKey = "v1/maps/manifest.staged";
inline constexpr std::string_view kStagingPublicKeyFile = "staging.pub";
// After publish() into a staging folder: refuses unless the folder's manifest verifies against the staging key's public
// line, writes <channel_dir>\staging.pub and moves v1/maps/manifest.signed to kStagedManifestKey (PUBLISH.STAGING).
Status seal_staging_channel(const std::filesystem::path& channel_dir, std::string_view staging_public_line);

enum class UploadPhase : u8 { Checking, Listing, Uploading, Confirming, Manifest, Done };
struct UploadProgress { UploadPhase phase{}; u64 blobs_total = 0, blobs_done = 0, bytes_total = 0, bytes_sent = 0; };
struct UploadOptions {
    RemoteStore* remote = nullptr; UploadSource* source = nullptr;
    std::string channel, public_key_line;
    // Every guild object in the folder (guilds/<id>/manifest, made by publish()) goes up after the channel manifest, also
    // when that one is already current; each must be this serial's, listed or removed as its own copy says. These two
    // lists only add a check: each id named must have its copy in the folder, of that kind. check_guild_ids applies.
    std::vector<std::string> guilds;
    std::vector<std::string> removed_guilds;   // named as removed: the copy must be revoked_guild_body, listing no map
    unsigned parallel = 4; bool plan_only = false; bool deep = false;
    // Rev 3a: Upload pieces / Check on a staging channel. The manifest is read from kStagedManifestKey and verified with
    // public_key_line (staging.pub); the store is latched (restrict_to_blobs) first; the missing blobs are uploaded and
    // confirmed; no ClosureProof is minted and no serial copy or manifest is written.
    bool blobs_only = false;
    std::chrono::system_clock::time_point now = std::chrono::system_clock::now();
    std::function<void(const UploadProgress&)> progress;   // job thread, <= 10 Hz
    std::function<bool()> cancelled;                       // job thread only
};
struct UploadReport {
    u64 blobs_in_manifest = 0, already_there = 0, to_upload = 0, uploaded = 0, uploaded_bytes = 0, damaged = 0, unverified = 0;
    std::string hosted_expires;   // the hosted manifest's `expires` after the run ("" when none)
    u64 local_serial = 0; std::optional<u64> remote_serial_before;
    bool remote_was_current = false, manifest_written = false; std::optional<bool> conditional_writes;
    u64 guild_manifests_written = 0;
    u64 listed_guilds = 0, removed_guilds = 0;   // the folder's guild objects the run sent or found current
    // Rev 2a (ruling 1): what the host probe found; nullopt when no blob was uploaded (no probe ran). Neither check
    // → blobs were confirmed by size only, and the run carries Warning PUBLISH.REMOTE_NO_CHECKSUM.
    std::optional<BodyChecks> body_checks;
    std::vector<std::string> uploaded_keys;
    std::string hosted_key_id;   // Rev 3a: the hosted manifest's signer key id (16 hex, read only); "" when none
};
Result<UploadReport> upload_channel(const UploadOptions&);

}  // namespace echo::publish
