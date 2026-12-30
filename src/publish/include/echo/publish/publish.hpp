#pragma once
#include <array>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#include <echo_contracts.hpp>
#include <echo/distribution/nevrmap_format.hpp>
#include <echo/distribution/stock_index.hpp>

namespace echo::nevrmap {
class IndexStockFacts;
}

// The custom-map publisher (CDN_DESIGN §4.2-§4.6, E2): a platform .nevrmap is cut into sha256 pieces, the pieces and
// the package index go to blobs/sha256/<hex>, and the channel manifest entry is merged, signed (minisign ED) and
// written last with If-Match.
namespace echo::publish {

using Sha256 = std::array<u8, 32>;
std::string hex_of(std::span<const u8>);

// The stock list the publisher re-checks every member against (E0's ECSH2 hashes; hashes only, never game bytes).
class StockList {
public:
    virtual ~StockList() = default;
    virtual bool has_key(u64 type, u64 name) const = 0;
    virtual bool has_bytes(const Sha256& decompressed_record_sha256) const = 0;
    virtual bool has_script_hash(u64 hash) const = 0;
    virtual bool has_script_file(const Sha256& dll_sha256) const = 0;
    // The name hash of the stock file of the first whole 4 KiB stock block anywhere in `bytes` (CDN_DESIGN 5.4).
    virtual std::optional<u64> find_stock_block(std::span<const u8> bytes) const = 0;
};

// Sorted vectors, binary-searched. Tests fill it directly; the CLI fills it from the stock file.
class SortedStockList final : public StockList {
public:
    std::vector<std::pair<u64, u64>> keys;
    std::vector<Sha256> bytes;
    std::vector<u64> script_hashes;
    std::vector<Sha256> script_files;
    dist::StockHashes   block_index;   // only its blocks are read
    void sort();   // call once after filling
    bool has_key(u64 type, u64 name) const override;
    bool has_bytes(const Sha256&) const override;
    bool has_script_hash(u64) const override;
    bool has_script_file(const Sha256&) const override;
    std::optional<u64> find_stock_block(std::span<const u8>) const override;
};

// The CLI's list: E0's ECSH2 stock hash file, read whole by dist::read_stock_hashes. An ECSH1 file has no block index
// and is refused (PUBLISH.STOCK_UNAVAILABLE), so nothing is published with the block check skipped.
Result<std::unique_ptr<StockList>> load_stock_list(const std::filesystem::path&);
// The editor's list (E3's Publish page): the same IndexStockFacts the export wrote the package against. Refused with
// facts.ready()'s reason while its hash lists cannot be built. `facts` must outlive the result.
Result<std::unique_ptr<StockList>> stock_list_of(const nevrmap::IndexStockFacts& facts);

struct PieceRule { u64 min_piece = nevrmap::kMinPiece; u64 max_piece = nevrmap::kMaxPiece; u8 anchor_below = nevrmap::kAnchorBelow; };

// A piece is a byte range of an extracted member file; nothing is copied until a piece is missing from the store.
struct Piece { std::string sha256; u64 size = 0; std::filesystem::path file; u64 offset = 0; };

struct Split {
    std::string id, version, platform, level, level_name, game_build, title, author, source_sha256;
    std::string index_json;                   // the package index with the real pieces, byte-deterministic
    std::string index_sha256;
    std::vector<Piece> pieces;                // every member's pieces, in member order (duplicates possible)
    std::vector<std::string> member_sha256;   // for the revocation check
    std::vector<u64> script_hashes;
    u64 bytes = 0;                            // the members' total size
    std::optional<Piece> thumbnail;
};

// scratch_dir receives the extracted members; it must stay until the pieces are uploaded. `stock` is every list the
// shipped bytes must miss (PC and Quest for a Quest package); `own_platform`, when given, is the package platform's
// own list, which a recipe's stock source and a rekey's stock script must be in (null: `stock`).
Result<Split> split_nevrmap(const std::filesystem::path& nevrmap, const StockList& stock, const std::filesystem::path& scratch_dir,
                            const PieceRule& = {}, const StockList* own_platform = nullptr);

struct StoredObject { std::vector<u8> bytes; std::string etag; };

// Where the blobs and the manifest live. The bucket host is an open question (Q4), so the publisher only sees this.
class BlobStore {
public:
    virtual ~BlobStore() = default;
    virtual Result<bool> exists(std::string_view key) = 0;
    virtual Result<std::optional<StoredObject>> get(std::string_view key) = 0;
    // if_match: nullopt writes unconditionally, "" requires that the key does not exist, otherwise the current etag.
    // A failed condition is the diagnostic code "PUBLISH.PRECONDITION".
    virtual Status put(std::string_view key, std::span<const u8> bytes, std::string_view content_type,
                       std::optional<std::string> if_match) = 0;
    // Every <id> with a guilds/<id>/manifest object, sorted. An id nevr would refuse is returned as found, so it is refused by name.
    virtual Result<std::vector<std::string>> guild_ids() = 0;
};
std::unique_ptr<BlobStore> dir_store(const std::filesystem::path& root);

// Our own seed file (never minisign's encrypted format), never committed and never printed.
struct SigningKey { std::array<u8, 8> key_id{}; std::array<u8, 32> seed{}; };
Status write_new_key(const std::filesystem::path& out);   // refuses to overwrite
Result<SigningKey> load_key(const std::filesystem::path&);
std::string public_key_line(const SigningKey&);           // base64 minisign public key, for maps.trusted_keys
std::string sign_minisign(const SigningKey&, std::span<const u8> msg, std::string_view trusted_comment);

// Rev 3a (R3.9.4) key arrival forms, told apart by content only. ImportedKey and import_key_bytes are in credentials.hpp
// beside SecretString, which their seed is held in.
enum class KeyForm : u8 { EcSeed, MinisignSecretPlain, MinisignSecretEncrypted, MinisignPublic, Unknown };
KeyForm detect_key_form(std::span<const u8> file_bytes);
class SecretString;
Result<SigningKey> signing_key_from_seed(const std::array<u8, 8>& key_id, const SecretString& seed);   // PUBLISH.KEY_FORMAT unless 32 bytes
SigningKey ephemeral_signing_key();   // staging only: a fresh random key id and seed, never stored
// RFC 7914 scrypt over BCrypt PBKDF2-HMAC-SHA256. N must be a power of two above 1; r, p >= 1. Refuses before allocating
// (PUBLISH.KEY_MEMORY) when 128*r*N or 128*r*p would pass 1 GiB.
Status scrypt(std::span<const u8> password, std::span<const u8> salt, u64 n, u32 r, u32 p, std::span<u8> out);

// The minisig text, a line "--", then the manifest body, in one object: no reader sees a body without its signature
// (Rev 2, finding 14). Every serial is also kept at serial_key(serial), written once.
inline constexpr std::string_view kSignedManifestKey = "v1/maps/manifest.signed";
std::string blob_key(std::string_view sha256_hex);
std::string serial_key(u64 serial);   // v1/maps/manifests/<serial>.signed

// nevr v6.18.1 reads a lobby group's maps from <base_url>guilds/<group id>/manifest and refuses a body that names no
// group (guild_missing) or another one (guild_mismatch). The channel manifest above stays the publisher's own record:
// each guild's object is its body with "guild" added first, signed by the same key at the same serial and expiry.
std::string guild_manifest_key(std::string_view guild);   // guilds/<id>/manifest
// nevr's IsPathSafeGroupId (1 to 64 of [0-9a-z-]), less the nil group id, which nevr never fetches.
bool is_valid_guild_id(std::string_view);
// A pasted id with spaces around it or in upper case (nevr lower-cases the session's group); nullopt when not valid.
std::optional<std::string> normalize_guild_id(std::string_view text);
// nullopt when `channel_body` is not a JSON object that opens with a key, as every body this publisher writes does.
std::optional<std::vector<u8>> guild_body(std::span<const u8> channel_body, std::string_view guild);
// The channel body a guild body was made from; nullopt when `guild_body` is not one for `guild`.
std::optional<std::vector<u8>> channel_body_of(std::span<const u8> guild_body, std::string_view guild);
// A removed guild's body: guild_body of the channel body with "maps" emptied, so its players stop mounting the channel's
// maps on their next fetch. Nothing goes into revoked_ids: nevr pools those across every group of a run.
std::optional<std::vector<u8>> revoked_guild_body(std::span<const u8> channel_body, std::string_view guild);
// The "maps" of a guild body is an empty object: the body reaches no blob.
bool lists_no_maps(std::span<const u8> guild_body);
// A signed guild object this publisher wrote for a removed guild: its trusted comment says "guild:<id> removed" and its
// body lists no map. The folder's copies are the record of who is served, so such a copy stays removed until listed again.
bool is_removed_guild_object(std::span<const u8> signed_object, std::string_view guild);
// The serial of a guild object that lists the guild; nullopt for a removed copy or one that does not read.
std::optional<u64> listed_guild_serial(std::span<const u8> signed_object, std::string_view guild);
// PUBLISH.GUILD when an id is not valid or is listed twice.
Status check_guild_ids(std::span<const std::string> guilds);

// nevr's PC4 rules, which every manifest E2 signs must pass (CDN_DESIGN 4.3).
bool is_valid_channel(std::string_view);   // [a-z0-9][a-z0-9.-]{0,63}
bool is_valid_version(std::string_view);   // 1 to 4 dotted parts of 1 to 9 digits, no leading zero

// The newest manifest this publisher signed or verified for a channel. The bucket may never go below it: that is the
// floor nevr keeps for its players, so a restored old bucket would be serial_down or serial_reuse to every one of them.
struct SerialFloor { u64 serial = 0; std::string body_sha256; };
// "<key file>.<channel>.floor", beside the key: the bucket is the untrusted side, so the floor never lives in it.
std::filesystem::path default_floor_file(const std::filesystem::path& key_file, std::string_view channel);
// A key change or a seed import (R3.9.2, R3.9.5): `to` gets `from`'s floor unless it already holds one as high, so the
// new key never signs on top of a manifest older than one the old key signed or saw. `from` is never changed; a
// damaged floor on either side is refused (PUBLISH.FLOOR) and nothing is written.
Status carry_floor(const std::filesystem::path& from, const std::filesystem::path& to, std::string_view channel);

struct ChannelOptions {
    BlobStore* store = nullptr;
    SigningKey key;
    std::string channel;                      // signed into every body; must match the bucket's channel
    std::vector<std::string> guilds;          // each gets guilds/<id>/manifest after every call (check_guild_ids)
    // Guilds taken off the list: each gets revoked_guild_body instead, also after every call. When a guild's object is
    // already at the current serial with other bytes, the call signs a new serial (nevr refuses serial_reuse).
    // A guild whose object is in the bucket is part of the record: a removed copy (is_removed_guild_object) is re-signed
    // as removed; any other copy that neither list names refuses the call with PUBLISH.GUILD before anything is written.
    std::vector<std::string> removed_guilds;
    // A removal takes off only the listed copy its caller read: removed_over[id] is that copy's serial. A removed id whose
    // bucket copy is listed at another serial, or with none given, refuses the call with PUBLISH.GUILD, because someone
    // listed it after the removal was decided. A copy already removed, or none, needs no serial.
    std::map<std::string, u64, std::less<>> removed_over;
    std::optional<std::string> rotate_from;   // the previous signer's public key line; required when the key id changes
    std::filesystem::path floor_file;         // empty: no publisher-side floor
    unsigned expires_days = 90;
    std::chrono::system_clock::time_point now = std::chrono::system_clock::now();
};

struct PublishReport {
    u64 uploaded = 0, skipped = 0, uploaded_bytes = 0;
    u64 serial = 0;
    std::string body_sha256;   // of the channel's current manifest body after the call
    bool manifest_written = false;
    u64 guild_manifests_written = 0;   // removed guilds' objects included
    u64 listed_guilds = 0, removed_guilds = 0;   // the guild objects the call signed (it re-signs every one in the bucket)
};

// Creates the channel at serial 1 in an empty bucket, or adds `channel` to a bucket a Rev 2 publisher wrote (serial+1).
// A no-op when the bucket already holds this channel; WRONG_CHANNEL when it holds another one. Every other call needs it.
Result<PublishReport> init_channel(const ChannelOptions&);

// §4.2 order: pieces, index, thumbnail, then the manifest last. An unchanged re-publish writes nothing. A Quest package
// is checked against the Quest and the PC lists (Rev 2, finding 6), so it needs quest_stock.
Result<PublishReport> publish(const ChannelOptions&, std::span<const std::filesystem::path> packages, const StockList& pc_stock,
                              const StockList* quest_stock, const std::filesystem::path& scratch_dir, const PieceRule& = {});
// Revoking an id also removes its entries into `retired`. A revocation never runs a version check.
Result<PublishReport> revoke(const ChannelOptions&, std::string_view id_or_sha256);
// Unlists an id on one platform, or on both when platform is empty, and writes each last version into `retired`, so a
// later publish of that id must go above it (nevr's version floors outlive the entry).
Result<PublishReport> remove_map(const ChannelOptions&, std::string_view id, std::string_view platform = {});
Result<PublishReport> refresh(const ChannelOptions&);   // the same maps, serial+1, a new expires

struct VerifyReport { u64 serial = 0; std::string expires; u64 blobs_checked = 0; };
// Signature, channel, expiry, replay, then every blob the manifest reaches is re-hashed.
Result<VerifyReport> verify_channel(BlobStore&, std::string_view public_key_line, std::string_view channel,
                                    std::chrono::system_clock::time_point now = std::chrono::system_clock::now());

}  // namespace echo::publish
