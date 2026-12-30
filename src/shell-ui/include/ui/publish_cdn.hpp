#pragma once
// Publish to CDN (CDN_DESIGN E3): one click exports the open map for PC (and for Quest as <id>_lowspec, unless the
// page's Quest box is off), cuts each package into pieces and uploads only the pieces the bucket does not
// have yet (E2's publish), then signs the channel manifest. The page (app/publish_cdn_panel.cpp) and the agent ops
// (app/agent/ops_cdn.cpp) share the one cdn_publisher().

#include <chrono>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <variant>
#include <vector>

#include <echo/foundation/hex_key.hpp>
#include <echo/publish/credentials.hpp>
#include <echo/distribution/nevrmap_writer.hpp>
#include <echo/distribution/play.hpp>
#include <echo/distribution/stock_index.hpp>
#include <echo/publish/publish.hpp>
#include <echo/publish/remote.hpp>
#include <echo/publish/signing.hpp>
#include <echo/publish/upload.hpp>

namespace echo::ui {

// Codes the page adds to E2's PUBLISH.* and E1's NEVRMAP.* ones.
inline constexpr std::string_view kCdnNoBucket = "CDN.PUBLISH.NO_BUCKET";
inline constexpr std::string_view kCdnChannel = "CDN.PUBLISH.CHANNEL";
inline constexpr std::string_view kCdnVersion = "CDN.PUBLISH.VERSION";
inline constexpr std::string_view kCdnVersionNotNewer = "CDN.PUBLISH.VERSION_NOT_NEWER";
inline constexpr std::string_view kCdnNoKey = "CDN.PUBLISH.NO_KEY";
inline constexpr std::string_view kCdnMapName = "CDN.PUBLISH.MAP_NAME";
inline constexpr std::string_view kCdnQuestRefused = "CDN.PUBLISH.QUEST";   // Blocking: the Quest half has no package
inline constexpr std::string_view kCdnBusy = "CDN.PUBLISH.BUSY";
// Rev 3a R3.9.3: no key signs this channel yet (Waiting), or only its public key is known (PublicOnly): Stage instead.
inline constexpr std::string_view kCdnNoSigningKey = "E_NO_SIGNING_KEY";
inline constexpr std::string_view kCdnNoPublicKey = "PUBLISH.NO_PUBLIC_KEY";
inline constexpr std::string_view kCdnNoStaging = "CDN.PUBLISH.NO_STAGING";
inline constexpr std::string_view kCdnStopped = "CDN.PUBLISH.STOPPED";
inline constexpr std::string_view kCdnKeyPlace = "CDN.PUBLISH.KEY_PLACE";   // the key is kept where it would be uploaded or committed
inline constexpr std::string_view kCdnGuild = "CDN.PUBLISH.GUILD";         // an entered guild id is not one nEVR can fetch
inline constexpr std::string_view kCdnNoGuild = "CDN.PUBLISH.NO_GUILD";    // no guild id: no nEVR v6.18.1 player would find the channel

// The hosted bucket the Publish button also uploads to (CDN_UPLOAD_DESIGN §5.6). Holds no secret: credentials live in
// Windows Credential Manager or the ECHO_CDN_* env vars only.
struct CdnRemoteSettings { bool enabled = false; std::string preset; publish::S3Settings s3; unsigned parallel = 4;
                           std::string account_id, jurisdiction = "default", public_url; };
struct CdnPublishSettings;

// The Host choices; the endpoint and region are templates the user completes from the host's dashboard.
struct CdnHostPreset { std::string_view key, label, endpoint, region; };
std::span<const CdnHostPreset> cdn_host_presets();
// Picks a preset and fills the endpoint and region from its template; "other" keeps what is typed.
Status apply_cdn_host_preset(CdnRemoteSettings&, std::string_view key);

// The hosted-bucket fields by the names cdn.set and the cdn kind take. No credential field exists: the
// ones named by is_cdn_credential_field are refused (CDN_UPLOAD_DESIGN §4.4).
inline constexpr std::string_view kCdnRemoteFields[] = {"remote.enabled",    "remote.preset",       "remote.endpoint",  "remote.region",
                                                        "remote.bucket",     "remote.prefix",       "remote.addressing", "remote.parallel",
                                                        "remote.account_id", "remote.jurisdiction", "remote.public_url"};
inline constexpr std::string_view kCdnAddressingNames[] = {"auto", "path", "virtual"};
inline constexpr std::string_view kCdnJurisdictions[] = {"default", "eu", "fedramp"};
bool is_cdn_credential_field(std::string_view name);
using CdnFieldValue = std::variant<bool, double, std::string>;
CdnFieldValue cdn_remote_field(const CdnRemoteSettings&, std::string_view field);   // a kCdnRemoteFields name
// Checks and sets one field; E_ARGS-style refusals carry the code kCdnRemoteField.
inline constexpr std::string_view kCdnRemoteField = "CDN.PUBLISH.REMOTE_FIELD";
Status set_cdn_remote_field(CdnRemoteSettings&, std::string_view field, const CdnFieldValue&);

// The target the engine gets (CDN_UPLOAD_DESIGN R3.1, R3.5). For r2 the endpoint is derived from the Account ID and
// jurisdiction, with region auto and Path addressing; the stored endpoint/region/addressing are ignored, not cleared.
// Other presets get remote.s3 as stored. Pure; validate() on the result says whether it is usable.
publish::S3Settings resolve_remote_target(const CdnRemoteSettings&);
bool                remote_target_configured(const CdnRemoteSettings&);   // the page's "Set up publishing..." gate
// What players put in config.yaml as maps.base_url: public_url + prefix + channel + "/"; "" when public_url is empty or
// the result breaks nevr's NormalizeCdnBase rule (https only, at most 200 characters).
std::string player_base_url(const CdnRemoteSettings&, std::string_view channel);
inline constexpr std::size_t kCdnPlayerBaseUrlMax = 200;

// publish_target.json (R3.2): the shareable target, never a secret, the channel, enabled or parallel. Import is all or
// nothing and turns the remote on; export refuses an incomplete target and never replaces a file that is not a target.
// Errors name the field or the rule, never the file's content.
inline constexpr std::string_view kCdnTargetSecret = "PUBLISH.TARGET_SECRET";
inline constexpr std::string_view kCdnTargetFormat = "PUBLISH.TARGET_FORMAT";
inline constexpr std::string_view kCdnTargetField = "PUBLISH.TARGET_FIELD";
inline constexpr std::string_view kCdnNotConfigured = "E_NOT_CONFIGURED";
inline constexpr std::size_t      kCdnTargetFileMax = 16 * 1024;
enum class CdnTargetFile : u8 { Absent, Target, Other };   // Target: replacing it needs the user's yes first
CdnTargetFile publish_target_file_kind(const std::filesystem::path&);
Status        import_publish_target(CdnRemoteSettings&, const std::filesystem::path& json);
Status        export_publish_target(const CdnRemoteSettings&, const std::filesystem::path& json);
void          remove_publish_target(CdnRemoteSettings&);   // Remove target: the target fields and enabled; credentials stay

// Publishing is opt-in (R3.3). Until a target is configured the page shows only Set up publishing...; the hosted
// section shows once it is configured and turned on. Nothing reads an EchoConstruct/cdn-upload/ credential, starts
// WinHTTP or opens a socket unless cdn_hosted_on.
struct CdnRemoteControls { bool set_up{}, hosted_choice{}, hosted_section{}; };
CdnRemoteControls   cdn_remote_controls(const CdnRemoteSettings&);
bool                cdn_hosted_on(const CdnRemoteSettings&);           // enabled and configured
publish::CredSource cdn_credential_source(const CdnRemoteSettings&);   // None, unread, unless cdn_hosted_on

// "Hosted channel expires <date> (in N days)" and the Warning at 14 days or less (PUBLISH.REMOTE_EXPIRING).
inline constexpr int kCdnExpiryWarnDays = 14;
std::optional<int> days_until_expiry(std::string_view expires, std::chrono::system_clock::time_point now);
std::string        cdn_expiry_line(std::string_view expires, std::chrono::system_clock::time_point now, bool hosted);
std::optional<Diagnostic> cdn_expiry_warning(std::string_view expires, std::chrono::system_clock::time_point now, bool hosted);
// The channel folder's own manifest `expires` ("" when there is none).
std::string folder_manifest_expires(const CdnPublishSettings&);

// §4.3 (d): a bucket folder on a network or non-NTFS/ReFS volume is a Warning, never a refusal (D12).
inline constexpr std::string_view kCdnRemoteDrive = "CDN.PUBLISH.REMOTE_DRIVE";
struct CdnDriveFacts { unsigned drive_type = 0; std::wstring filesystem; };
inline std::function<CdnDriveFacts(const std::filesystem::path& volume_root)> g_cdn_drive_hook;   // tests only
std::optional<Diagnostic> cdn_folder_drive_warning(const std::filesystem::path& bucket_dir);

// One Info line when the credentials come from the environment (§4.4 residual), and the source as cdn.status names it.
std::string_view cdn_credentials_name(publish::CredSource);   // "environment", "credential manager", "none"

// Export upload script...: upload_<channel>.ps1 runs `ec_publish upload` with the page's settings (same engine, same
// order) and names a .pub beside it; it holds no secret. Refused inside the bucket folder.
std::filesystem::path ec_publish_beside_editor();   // empty when ec_publish.exe is not beside this exe
Status export_cdn_upload_script(const CdnPublishSettings&, const std::filesystem::path& script, const std::filesystem::path& ec_publish);

// Must-fail switch for the U5 rows: the named control's behaviour is broken on purpose (publish_cdn_tests --<x>-mutant).
inline std::string g_cdn_ui_mutant;

using CdnGuildNames = std::map<std::string, std::string, std::less<>>;

struct CdnPublishSettings {
    std::filesystem::path bucket_dir;     // the local-folder bucket; each channel is its own folder (its own base URL)
    std::string           channel{"main"};
    std::filesystem::path key_file;       // E2's seed file, chosen by the user; never committed, printed or logged
    unsigned              expires_days{90};
    bool                  quest{true};    // also publish <id>_lowspec (needs the Quest data folder)
    // The last version this PC published, per "<channel>/<map id>", so the page suggests the next one and never
    // offers one E2 would refuse as VERSION_DOWN or VERSION_REUSE.
    std::vector<std::pair<std::string, std::string>> published;
    CdnRemoteSettings     remote;         // ini keys remote.enabled|preset|endpoint|region|bucket|prefix|addressing|parallel
    // Rev 3a R3.9.1: key.<id>.public|store|class and channel.<name>.key|previous|players; no line holds a secret.
    std::vector<publish::KeyRecord>     keys;
    std::vector<publish::ChannelRecord> channels;
    std::string                         official_trust{"unknown"};   // signing.official_trust: compiled|configured|unknown
    std::filesystem::path               settings_root;   // the ini's folder (not saved): credman floors and staging live under it
    std::optional<foundation::HexKey>   staging_owner;   // staging.owner: the random id in the mark of every staging folder the editor made
    // guilds: the lobby group ids whose players get the channel. nEVR v6.18.1 reads only guilds/<id>/manifest, so publishing
    // needs one (kCdnNoGuild); set_cdn_guilds lets in no id nEVR would refuse.
    std::vector<std::string>            guilds;
    // guilds.removed: ids taken off guilds and not yet signed removed. The next publish, revoke or refresh signs each one a
    // manifest with no maps, which the upload sends, so its players stop getting the channel at once instead of at the old
    // copy's expiry; the id is then dropped here (forget_removed_guilds), since the folder keeps that copy removed.
    std::vector<std::string>            removed_guilds;
    // The serial of the folder's listed copy each removal takes off, read when the id left Guild ids (ChannelOptions).
    std::map<std::string, u64, std::less<>> removed_over;
    CdnGuildNames                       guild_names;   // optional names the user gave, by id (listed and removed)
    // A guilds= or guilds.removed= ini line that did not parse, kept as it was: guild_blocker refuses every signing action
    // and save writes it back, so no id is dropped. set_cdn_guilds clears both.
    std::string                         damaged_guilds_line, damaged_removed_line;
};

// The Guild ids field as typed: one entry per line, an id (trimmed and lower-cased) or "id = name"; the name runs to the end
// of its line, commas included, and ids before the = may share a line, separated by commas. All or nothing: an id that is
// not valid refuses the text with kCdnGuild, naming that id, and nothing changes. "" clears it. An id no longer in the text
// moves to removed_guilds, keeping its name, with the serial of the folder's listed copy; one typed again leaves it.
Status      set_cdn_guilds(CdnPublishSettings&, std::string_view text);
// Only "\n" text reads back through set_cdn_guilds unchanged: a name may hold ", ".
std::string cdn_guilds_text(const CdnPublishSettings&, std::string_view separator = ", ");          // "a = Echo Lounge, b"
std::string cdn_removed_guilds_text(const CdnPublishSettings&, std::string_view separator = ", ");  // "a = Echo Lounge, b"
std::string cdn_guild_label(const CdnPublishSettings&, const std::string& id);               // its name, else the id
// kCdnNoGuild. Publish needs a listed guild; Revoke, Refresh and Upload also run for removed guilds only (removed_suffice),
// pending here or already in the channel folder.
std::optional<Diagnostic> guild_blocker(const CdnPublishSettings&, bool removed_suffice = false);

CdnPublishSettings load_cdn_publish_settings(const std::filesystem::path& ini);
Status             save_cdn_publish_settings(const CdnPublishSettings&, const std::filesystem::path& ini);

// What a publish would read and sign with, as the Publish page shows it and cdn.status reports it: one function
// feeds both, so the agent sees what the user sees. Holds no part of the key.
enum class CdnFolderSource : u8 { None, Setting, Detected, Environment };
std::string_view cdn_folder_source_name(CdnFolderSource);   // "none", "setting", "auto-detected", "env var"
struct CdnFolderState {
    std::filesystem::path folder;   // the folder in effect; when none is found, the setting (or empty)
    CdnFolderSource       source{CdnFolderSource::None};
    bool                  valid{};
};
std::string cdn_folder_line(const CdnFolderState&);   // "D:\x (auto-detected)", "D:\x (setting, not valid)", "(not found)"
inline constexpr std::string_view kCdnRemoteBucketState = "not configured";   // until a remote bucket is configured
struct GameDiscovery;
struct CdnPublishSources {
    CdnFolderState quest_files;     // the Quest game's packages; valid: a Quest version can be made and checked
    CdnFolderState pc_stock;        // the PC game files the stock index hashes; valid needs the game folder too
    CdnFolderState game;            // the Echo VR install the stock index reads the shipped file list from
    bool           key_present{};   // a key signs the channel: by its ini record, and for a file key its file exists
};
CdnPublishSources cdn_publish_sources(const CdnPublishSettings&, const std::filesystem::path& quest_data,
                                      const std::filesystem::path& pc_corpus, const GameDiscovery& game);

bool                  is_valid_channel_name(std::string_view);   // nevr's [a-z0-9][a-z0-9.-]{0,63}, not ending in a dot
// Dotted numbers compared field by field ("1.10" > "1.9", "1.0" == "1"); nullopt when either is not dotted numbers.
std::optional<int>    compare_versions(std::string_view a, std::string_view b);
std::string           next_cdn_version(std::string_view last);   // "1.4" -> "1.5"; "" -> "1"
std::filesystem::path channel_folder(const CdnPublishSettings&);
std::string           last_published(const CdnPublishSettings&, std::string_view map_id);   // "" when never

// Which key signs the current channel, from the ini records and key_file only: it never reads a key file or the
// Credential Manager, so the page and cdn.status take it at every refresh. key is nullopt for the legacy key_file.
struct CdnSigning {
    publish::ResolvedSigning::State  state{publish::ResolvedSigning::State::Waiting};
    std::optional<publish::KeyRecord> key;
    std::optional<std::string>        rotate_from;
    std::filesystem::path             floor_file;
    std::vector<Diagnostic>           findings;   // the resolver's: KEY_NOT_OFFICIAL, FLOOR_PATH, KEY_UNKNOWN (Blocking), KEY_OWN (Info)
};
CdnSigning  cdn_signing(const CdnPublishSettings&);
std::string cdn_signing_state_name(publish::ResolvedSigning::State);   // "signer", "public_only", "waiting"
// A signing key as the user reads it, its name beside its fingerprint (FWR-84, FWR-102): "Release key (fingerprint 08a1
// b2c3 d4e5 f607)". The name is the label typed at import, else "unnamed signing key #<n>", numbered once in the
// per-user table. Main thread only, as all naming is.
std::string cdn_key_name(const publish::KeyRecord&);
std::string cdn_key_text(const publish::KeyRecord&);
// The recorded key with this id, as cdn_key_text shows it; an id with no record is never shown.
std::string cdn_key_text(const CdnPublishSettings&, const std::array<u8, 8>& id);
// Choose key..., Make a new key... and cdn.set key_file: the seed file's public half becomes a store=file, class=own
// record bound to the current channel. The key that signed the channel before becomes `previous` (rotation). Refused
// on a players' channel (PUBLISH.KEY_NOT_OFFICIAL). Reads the file, so only on the user's action.
Status bind_signing_key_file(CdnPublishSettings&, const std::filesystem::path& key_file);
// Import signing key... (R3.9.4): the form is read from the bytes (seed, minisign secret with or without a password,
// minisign public). A secret goes to the Credential Manager only (store=credman); a public key is store=public. The key
// is bound to the current channel as bind_signing_key_file binds, with rotation and the players' guard checked before
// anything is stored. `official` is the "This is the official key from the key holder" tick; otherwise class own.
// `source_file` is where the bytes came from: a seed's floors beside it (<file>.<channel>.floor) are copied to the
// Credential Manager key's place, keeping the higher (R3.9.2).
// `label` is the name typed for the key; an empty one keeps the name a re-imported key already has.
Status import_signing_key(CdnPublishSettings&, std::span<const u8> file_bytes, const publish::SecretString* password, bool official,
                          const std::filesystem::path& source_file = {}, std::string_view label = {});
// Choose key...: an ec_publish seed file is bound by its path (store=file); a minisign key is imported as class own.
Status choose_signing_key(CdnPublishSettings&, const std::filesystem::path& key_file, const publish::SecretString* password);
// The current channel's players' flag (R3.9.1): the page's checkbox and the cdn entity's channel.players field.
inline constexpr std::string_view kCdnChannelPlayersField = "channel.players";
bool cdn_channel_players(const CdnPublishSettings&);
std::optional<std::array<u8, 8>> cdn_key_id_from_text(std::string_view);   // the shown or the stored form
// Change signing key... (R3.9.5): binds the recorded key to the current channel. The key that signed it becomes
// `previous`, and its serial floor is carried to the new key's floor, keeping the higher, so no older manifest can be
// signed over. The players' guard applies. Reads no key and no credential.
Status change_cdn_signing_key(CdnPublishSettings&, const std::array<u8, 8>& key_id);
// Forget signing key (R3.9.6): deletes a Credential Manager key's entry. Its record stays as store=public, so the
// channels it signed keep its public key for the next rotation. No file is deleted, floors included; a file key is refused.
Status forget_cdn_signing_key(CdnPublishSettings&, const std::array<u8, 8>& key_id);
// Make a test key (R3.9.6): a fresh class-test key in the Credential Manager, bound to the current channel. Refused on
// a players' channel before anything is made. Returns the public key line, never the key.
Result<std::string> make_cdn_test_key(CdnPublishSettings&);
// cdn.status's signing fields, from the ini records only (R3.9.7): state, key id, store, class and public key line.
std::string cdn_signing_json(const CdnPublishSettings&);
void set_cdn_channel_players(CdnPublishSettings&, bool players);
// Unmarking the players' channel lifts the official-key guard, so the page and the agent ask first, with this text.
std::string cdn_unmark_players_explanation(std::string_view channel);
// set_fields channel.players: marking applies at once. Unmarking the players' channel writes nothing and returns
// true: the caller asks (Ask::UnmarkPlayers) and the user's click unmarks.
bool cdn_players_write_asks(CdnPublishSettings&, bool players);

// Staging (R3.9.3): <settings root>\publish_staging\<channel>\, rebuilt by each Stage, sealed so only Upload pieces reads it.
std::filesystem::path cdn_staging_folder(const CdnPublishSettings&);
bool                  cdn_staged(const CdnPublishSettings&);   // a sealed staging folder exists for the channel
// Staging deletion (audit F2). The editor deletes only a staging folder it made: making one writes kStagingOwnerFile
// holding settings.staging_owner. Deleting refuses, before anything is removed, a folder without that mark, one that
// holds or lies in a protected folder (both ways, case-insensitive, links and junctions resolved), and one holding
// any link or junction; it never walks through one.
inline constexpr std::wstring_view kStagingOwnerFile = L"echo_staging_owner.txt";
std::optional<foundation::HexKey> new_staging_owner();   // 16 bytes from the system random generator; nullopt if it fails
// The bucket folder, the open project and the export folder (<settings root>\cdn_publish).
std::vector<std::filesystem::path> cdn_protected_folders(const CdnPublishSettings&, const std::filesystem::path& project_dir);
// Makes the channel's staging folder and its mark when it is missing; with `rebuild`, first deletes the old one.
Status prepare_staging_folder(const CdnPublishSettings&, const std::filesystem::path& project_dir, bool rebuild);
Status remove_staging_folder(const CdnPublishSettings&, const std::filesystem::path& project_dir);   // absent: nothing to do
// Choose folder... and cdn.set bucket_dir: a bucket folder that holds or lies in <settings root>\publish_staging is refused.
std::optional<Diagnostic> bucket_folder_blocker(const CdnPublishSettings&, const std::filesystem::path& bucket_dir);
// Stage's signing half: `channel` (its store over the staging folder) is signed by a fresh ephemeral key, with no floor
// and no rotation, through init_channel and `publish_into`. With `seal`, the folder is then sealed
// (seal_staging_channel), so the normal upload mode and `ec_publish upload` find no published manifest in it.
// staging_line, when given, receives the staging key's public line (public; nothing trusts it).
Result<publish::PublishReport> stage_channel(const std::filesystem::path& staging, publish::ChannelOptions channel, bool seal,
                                             const std::function<Result<publish::PublishReport>(publish::ChannelOptions&)>& publish_into,
                                             std::string* staging_line = nullptr);

// Every reason Publish cannot start, each with its fix; empty: it can. Reads no stock file and hashes nothing, so
// the page re-runs it whenever an input changes. The stock checks run in the job (make_editor_stock_facts).
std::vector<Diagnostic> cdn_publish_blockers(const CdnPublishSettings&, std::string_view map_id, std::string_view version,
                                             const std::filesystem::path& project_dir);
// Stage's: the same, with the signing key replaced by the staging folder's place (never in the bucket, project or git).
std::vector<Diagnostic> cdn_stage_blockers(const CdnPublishSettings&, std::string_view map_id, std::string_view version,
                                           const std::filesystem::path& project_dir);

// Refused (kCdnKeyPlace) when the key file lies in the bucket folder (a sync uploads it whole), in the open project's
// folder, or in any git work tree (a commit publishes it). An empty folder is not checked; a path that cannot be
// resolved counts as inside.
std::optional<Diagnostic> key_place_blocker(const std::filesystem::path& key_file, const std::filesystem::path& bucket_dir,
                                            const std::filesystem::path& project_dir);

// The Quest half (CDN E4), given by the job that ran the Quest export. Empty: Quest is off for this publish.
struct QuestPackageInput {
    const dist::MapFile&                  pc_map;
    const nevrmap::StockFacts&            pc_stock;          // the PC package's facts: E4 checks Quest bytes against both
    std::span<const nevrmap::StockMark>   derived_marks;
    nevrmap::Sha256                       source_sha256{};   // the PC package's, so the platforms pin together (6.5)
    std::filesystem::path                 out_dir;
};
struct QuestPackage {
    std::filesystem::path                    package;       // <id>.android-arm64.nevrmap, level <id>_lowspec
    std::shared_ptr<const void>              stock_owner;   // the Quest stock index quest_stock reads; destroyed after it
    std::unique_ptr<publish::StockList>      quest_stock;   // E2 checks a Quest package against this and the PC list
    std::vector<Diagnostic>                  stand_ins;     // NEVRMAP.QUEST_STANDIN and the like, each with its reason
};
using QuestPackager = std::function<Result<QuestPackage>(const QuestPackageInput&)>;

// One piece, index, thumbnail or manifest object written to the bucket.
struct CdnUpload {
    std::string key;
    u64         bytes{};
};

// What a run has done so far; the job thread writes it and the page and the agent read copies.
struct CdnRunView {
    std::string             doing;          // "Exporting...", "Uploading...", ...; the last step once done
    std::string             map_id, version, channel;
    std::vector<CdnUpload>  uploaded;
    u64                     uploaded_bytes{}, already_there{};
    std::vector<Diagnostic> findings;       // every refusal (Blocking) and stand-in or route (Warning, Info), with its reason
    std::optional<u64>      serial;         // the manifest serial signed; nullopt: no manifest was written
    bool                    revoke{};
    bool                    done{}, ok{};
    // The hosted-bucket upload; the fields above keep their meaning (folder writes).
    std::string             upload_phase, remote_line;
    u64                     upload_blobs_total{}, upload_blobs_done{}, upload_bytes_total{}, upload_bytes_sent{};
    std::optional<bool>     remote_uploaded;
    bool                    dry_run{};
    std::string             hosted_expires;
    u64                     damaged{}, unverified{};
    std::optional<bool>     conditional_writes;   // the host probe's verdict, when an upload ran
    std::optional<u64>      hosted_serial;        // the hosted manifest's serial after the run
};

class CdnRun {
public:
    CdnRun(std::string map_id, std::string version, std::string channel, bool revoke);
    CdnRunView view() const;
    bool       done() const;
    u64        revision() const;   // changes with every update, so a reader copies the view only then
    void       step(std::string doing);
    void       found(std::span<const Diagnostic>);
    void       uploaded(std::string key, u64 bytes);
    void       already_there();
    void       finish(bool ok, std::optional<u64> serial);
    void       cancel();
    bool       cancel_requested() const;
    void       upload_progress(const publish::UploadProgress&);
    // The upload tail's outcome: uploaded or not, the plain line, and the engine's report when one came back.
    void       upload_result(bool uploaded, std::string remote_line, const publish::UploadReport*);
    // Stop upload closes the store's in-flight requests at once (Rev 2, M3). Detach (null) before the store dies.
    void       attach_remote(publish::RemoteStore*);
    void       set_dry_run(bool);

private:
    mutable std::mutex     mutex_;
    CdnRunView             view_;
    u64                    revision_{};
    bool                   cancel_requested_{};
    publish::RemoteStore*  remote_{};
};

// Set on an Export job by the page (JobRequest::cdn_publish): after the .kfclvl, the job writes the packages and
// runs run_cdn_publish on its own worker thread.
struct CdnPublishRequest {
    CdnPublishSettings      settings;
    std::string             version;
    std::filesystem::path   scratch;      // the export and the packages; E2's extracted members (split\) are removed after the run
    std::filesystem::path   hash_cache;   // the stock hash list (ECSH2) kept between runs; empty = hashed once per process
    std::shared_ptr<CdnRun> run;
    std::filesystem::path   project_dir;   // the open project's folder, which may not hold the key
    bool                    dry_run = false;
    bool                    stage = false;   // Stage: sign with an ephemeral key into the staging folder; nothing uploads
    std::optional<u64>      approved;   // inputs_mark of what the user's yes was for: the job doesn't start on anything else
};

// The job's half: the PC package (E1, Publish stock facts), the Quest package (`quest`, required when
// settings.quest), then E2's publish into the channel folder, which re-checks every member against the same stock.
// Records every step, upload and finding in request.run and finishes it.
Status run_cdn_publish(const CdnPublishRequest&, const dist::MapFile&, const dist::StockIndex&,
                       std::span<const nevrmap::StockMark> derived_marks, const std::filesystem::path& kfclvl,
                       const QuestPackager& quest, const std::function<bool()>& cancelled);

// The upload tail shared by run_cdn_publish, start_revoke's task and start_upload: the channel folder to the hosted bucket.
Status run_cdn_upload(const CdnPublishSettings&, CdnRun&, bool deep, bool plan_only, const std::function<bool()>& cancelled);

// The editor's one publisher: the page's settings, the latest run, and the worker that revokes and makes keys.
class CdnPublisher {
public:
    ~CdnPublisher();
    void               load(const std::filesystem::path& ini);
    CdnPublishSettings settings() const;
    std::filesystem::path settings_file() const;   // empty until load()
    void               set_settings(CdnPublishSettings);   // saved at once
    void               remember_published(std::string_view channel, std::string_view map_id, std::string_view version);
    // After a signing that wrote these removed copies: the folder keeps them removed, and a removal kept here would
    // empty the guild again once another editor lists it.
    void               forget_removed_guilds(const std::vector<std::string>& signed_removed);
    // The version the page shows (typed, or set by the agent's cdn.set); not saved.
    std::string        version() const;
    void               set_version(std::string);
    u64                generation() const;   // changes whenever the settings or the version do
    // The map the page last showed (the open map), so the agent's cdn.status checks the same one.
    std::string        map_id() const;
    void               set_map_id(std::string);

    // A new run for an Export job (the page's Publish) becomes the latest; null while a run is going.
    std::shared_ptr<CdnRun> begin_publish(std::string map_id, std::string version);
    std::shared_ptr<CdnRun> latest() const;
    bool                    busy() const;

    // Off the UI thread: E2's revoke of `map_id` in the channel, and a new key file (never over an existing file).
    Status start_revoke(std::string map_id);
    Status start_new_key(std::filesystem::path out, const std::filesystem::path& project_dir);
    // Off the UI thread on worker_: Upload again / Check / Repair / plan, Refresh (new expiry), Test connection.
    Status start_upload(bool deep, bool plan_only);
    Status start_refresh();
    Status start_test_connection();
    // Staging (R3.9.3): Upload pieces sends the staged blobs to the real channel prefix (blobs_only; plan_only is the
    // staging Check). Discard staging deletes the staging folder; the caller asks first.
    Status start_upload_pieces(bool plan_only);
    Status discard_staging(const std::filesystem::path& project_dir);
    void   ensure_staging_owner();   // gives the settings a staging.owner (saved) before the first Stage
    // Import publish target... / Export publish target... / Remove target, saved at once. The caller asks first.
    Status import_target(const std::filesystem::path& file);
    // Change signing key... / Forget signing key / Make a test key on `channel`, saved at once. The caller asks first.
    Status change_signing_key(std::string_view channel, const std::array<u8, 8>& key_id);
    Status forget_signing_key(const std::array<u8, 8>& key_id);
    Status make_test_key(std::string_view channel);
    Status unmark_players(std::string_view channel);
    Status export_target(const std::filesystem::path& file) const;
    void   remove_target();
    void   cancel();     // the latest run's Stop upload
    void   shutdown();   // cancel, abort, join worker_; called from the app shutdown sequence (Rev 2, M3)

    // The assistant asks; the page shows the question and only the user's click acts (cdn.publish, cdn.revoke,
    // cdn.publish {dry_run}, cdn.forget_credentials, and the ec_job kinds cdn_upload {upload|repair} and cdn_refresh).
    enum class Ask : u8 { None, Publish, Revoke, PublishDryRun, Upload, Repair, Refresh, ForgetCredentials, ImportTarget, ExportTarget, RemoveTarget,
                    Stage, UploadPieces, DiscardStaging, ChangeSigningKey, ForgetSigningKey, MakeTestKey, UnmarkPlayers };
    void ask(Ask);
    Ask  take_ask();
    Ask  pending_ask() const;
    // The file cdn.import_target / cdn.export_target named; the page acts on it only on the user's click.
    void                  ask_with_path(Ask, std::filesystem::path);
    std::filesystem::path asked_path() const;
    // cdn.bind_signing_key / forget_signing_key / make_test_key: the channel and key id they name, never key material.
    void                             ask_signing(Ask, std::string channel, std::optional<std::array<u8, 8>> key_id);
    std::string                      asked_channel() const;
    std::optional<std::array<u8, 8>> asked_key() const;

private:
    Status start_task(std::shared_ptr<CdnRun>, std::function<void(CdnRun&)>);

    mutable std::mutex      mutex_;
    std::filesystem::path   ini_;
    CdnPublishSettings      settings_;
    std::string             version_;
    std::string             map_id_;
    u64                     generation_{};
    std::shared_ptr<CdnRun> latest_;
    std::thread             worker_;
    Ask                     ask_{Ask::None};
    std::filesystem::path   ask_path_;
    std::string             ask_channel_;
    std::optional<std::array<u8, 8>> ask_key_;
};

CdnPublisher& cdn_publisher();

}  // namespace echo::ui
