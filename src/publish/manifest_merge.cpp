#include <algorithm>
#include <cstdlib>
#include <functional>
#include <map>
#include <set>
#include <unordered_set>
#include <yyjson.h>
#include <echo/foundation/primitives.hpp>
#include <echo/foundation/work_counters.hpp>
#include "publish_internal.hpp"

namespace echo::publish {
using namespace detail;

std::string blob_key(std::string_view sha256_hex) { return "blobs/sha256/" + std::string(sha256_hex); }
std::string serial_key(u64 serial) { return "v1/maps/manifests/" + std::to_string(serial) + ".signed"; }
std::string guild_manifest_key(std::string_view guild) { return "guilds/" + std::string(guild) + "/manifest"; }

bool is_valid_guild_id(std::string_view guild) {
    constexpr std::string_view kNilGroup = "00000000-0000-0000-0000-000000000000";
    if (guild.empty() || guild.size() > 64 || guild == kNilGroup) return false;
    return std::all_of(guild.begin(), guild.end(), [](char c) { return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-'; });
}

std::optional<std::string> normalize_guild_id(std::string_view text) {
    const auto first = text.find_first_not_of(" \t\r\n");
    if (first == std::string_view::npos) return std::nullopt;
    text = text.substr(first, text.find_last_not_of(" \t\r\n") - first + 1);
    std::string id(text);
    for (char& c : id) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    if (!is_valid_guild_id(id)) return std::nullopt;
    return id;
}

namespace {
std::string guild_prefix(std::string_view guild) { return "{\"guild\":\"" + std::string(guild) + "\","; }
}

std::optional<std::vector<u8>> guild_body(std::span<const u8> channel_body, std::string_view guild) {
    if (channel_body.size() < 2 || channel_body[0] != '{' || channel_body[1] != '"') return std::nullopt;
    const std::string prefix = guild_prefix(guild);
    std::vector<u8> body(prefix.begin(), prefix.end());
    body.insert(body.end(), channel_body.begin() + 1, channel_body.end());
    return body;
}

std::optional<std::vector<u8>> channel_body_of(std::span<const u8> guild_body, std::string_view guild) {
    const std::string prefix = guild_prefix(guild);
    if (guild_body.size() <= prefix.size() || !std::equal(prefix.begin(), prefix.end(), guild_body.begin())) return std::nullopt;
    std::vector<u8> body{'{'};
    body.insert(body.end(), guild_body.begin() + static_cast<std::ptrdiff_t>(prefix.size()), guild_body.end());
    return body;
}

Status check_guild_ids(std::span<const std::string> guilds) {
    std::set<std::string_view> seen;
    for (const std::string& guild : guilds) {
        if (!is_valid_guild_id(guild)) {
            return fail_status("PUBLISH.GUILD", "A guild id is 1 to 64 lowercase letters, digits or '-', and not the nil id "
                                                "00000000-0000-0000-0000-000000000000.", guild);
        }
        if (!seen.insert(guild).second) return fail_status("PUBLISH.GUILD", "The guild id is listed twice.", guild);
    }
    return {};
}

namespace {

constexpr std::size_t kManifestCap = 4u << 20;
constexpr int kManifestAttempts = 3;   // the first try and two retries after an If-Match refusal (§8 E2)

struct MutDoc {
    yyjson_mut_doc* doc = nullptr;
    MutDoc() = default;
    explicit MutDoc(yyjson_mut_doc* d) : doc(d) {}
    ~MutDoc() { if (doc) yyjson_mut_doc_free(doc); }
    MutDoc(MutDoc&& o) noexcept : doc(std::exchange(o.doc, nullptr)) {}
    MutDoc& operator=(MutDoc&& o) noexcept { std::swap(doc, o.doc); return *this; }
    yyjson_mut_val* root() const { return yyjson_mut_doc_get_root(doc); }
};

struct Channel {
    bool exists = false;
    std::string etag;            // of the signed object; "" when there is none yet
    std::vector<u8> body;
    std::string body_sha256;
    std::string channel;         // "" when the body has none (a Rev 2 publisher's bucket)
    u64 serial = 0;
    std::string expires;
    MutDoc doc;
};

std::string_view str_of(yyjson_mut_val* v) {
    return yyjson_mut_is_str(v) ? std::string_view(yyjson_mut_get_str(v), yyjson_mut_get_len(v)) : std::string_view{};
}

yyjson_mut_val* object_at(yyjson_mut_doc* doc, yyjson_mut_val* parent, const char* key) {
    yyjson_mut_val* v = yyjson_mut_obj_get(parent, key);
    if (!yyjson_mut_is_obj(v)) {
        v = yyjson_mut_obj(doc);
        yyjson_mut_obj_put(parent, yyjson_mut_strcpy(doc, key), v);
    }
    return v;
}

void put_str(yyjson_mut_doc* doc, yyjson_mut_val* obj, const char* key, std::string_view value) {
    yyjson_mut_obj_put(obj, yyjson_mut_strcpy(doc, key), yyjson_mut_strncpy(doc, value.data(), value.size()));
}
void put_uint(yyjson_mut_doc* doc, yyjson_mut_val* obj, const char* key, u64 value) {
    yyjson_mut_obj_put(obj, yyjson_mut_strcpy(doc, key), yyjson_mut_uint(doc, value));
}
yyjson_mut_val* pin(yyjson_mut_doc* doc, std::string_view sha, u64 size) {
    yyjson_mut_val* v = yyjson_mut_obj(doc);
    put_str(doc, v, "sha256", sha);
    put_uint(doc, v, "size", size);
    return v;
}

bool array_has(yyjson_mut_val* arr, std::string_view s) {
    yyjson_mut_val* item;
    yyjson_mut_arr_iter it = yyjson_mut_arr_iter_with(arr);
    while ((item = yyjson_mut_arr_iter_next(&it)) != nullptr) {
        if (str_of(item) == s) return true;
    }
    return false;
}

// nevr's VersionParts exactly: an entry nevr calls bad_version refuses the whole manifest for every player.
std::optional<std::vector<u64>> dotted(std::string_view v) {
    std::vector<u64> parts;
    std::size_t at = 0;
    while (true) {
        const auto dot = v.find('.', at);
        const auto part = v.substr(at, dot == std::string_view::npos ? std::string_view::npos : dot - at);
        if (part.empty() || part.size() > 9 || (part.size() > 1 && part[0] == '0')
            || part.find_first_not_of("0123456789") != std::string_view::npos) {
            return std::nullopt;
        }
        parts.push_back(std::strtoull(std::string(part).c_str(), nullptr, 10));
        if (parts.size() > 4) return std::nullopt;
        if (dot == std::string_view::npos) break;
        at = dot + 1;
    }
    return parts;
}

int compare_versions(const std::vector<u64>& a, const std::vector<u64>& b) {
    for (std::size_t i = 0; i < std::max(a.size(), b.size()); ++i) {
        const u64 x = i < a.size() ? a[i] : 0, y = i < b.size() ? b[i] : 0;
        if (x != y) return x < y ? -1 : 1;
    }
    return 0;
}

MutDoc empty_manifest(std::string_view channel) {
    MutDoc d(yyjson_mut_doc_new(nullptr));
    yyjson_mut_val* root = yyjson_mut_obj(d.doc);
    yyjson_mut_doc_set_root(d.doc, root);
    put_str(d.doc, root, "schema", "nevr-maps-manifest");
    put_uint(d.doc, root, "schema_version", 1);
    put_str(d.doc, root, "channel", channel);
    put_uint(d.doc, root, "serial", 0);
    put_str(d.doc, root, "expires", "");
    yyjson_mut_obj_put(root, yyjson_mut_strcpy(d.doc, "revoked_ids"), yyjson_mut_arr(d.doc));
    yyjson_mut_obj_put(root, yyjson_mut_strcpy(d.doc, "revoked_sha256"), yyjson_mut_arr(d.doc));
    yyjson_mut_obj_put(root, yyjson_mut_strcpy(d.doc, "maps"), yyjson_mut_obj(d.doc));
    return d;
}

// Reads the current signed manifest and proves it is the newest one this channel published.
Result<Channel> load_channel(BlobStore& store, std::string_view public_key, const std::optional<std::string>& rotate_from,
                             std::string_view channel) {
    Channel ch;
    const auto object = store.get(kSignedManifestKey);
    if (!object.ok()) return carry<Channel>(object.diagnostics());
    if (!object.value()) {
        const auto first = store.exists(serial_key(1));
        if (!first.ok()) return carry<Channel>(first.diagnostics());
        if (first.value()) {
            return fail<Channel>("PUBLISH.REPLAY", "The channel has published manifests but no current one; restore it before publishing.",
                                 std::string(kSignedManifestKey));
        }
        ch.doc = empty_manifest(channel);
        return ch;
    }
    ch.exists = true;
    ch.etag = object.value()->etag;
    std::string sig;
    if (object.value()->bytes.size() > kManifestCap + 4096 || !split_signed_object(object.value()->bytes, &sig, &ch.body)) {
        return fail<Channel>("PUBLISH.MANIFEST_MALFORMED", "The current signed manifest is not a minisig followed by a body.");
    }
    SigResult r = verify_with(ch.body, sig, public_key);
    if (r == SigResult::WrongKey && rotate_from) r = verify_with(ch.body, sig, *rotate_from);
    if (r == SigResult::WrongKey) {
        return fail<Channel>("PUBLISH.KEY_MISMATCH",
                             "The current manifest is signed by another key; pass the previous public key with --rotate to take over.");
    }
    if (r != SigResult::Ok) {
        return fail<Channel>("PUBLISH.BAD_SIGNATURE", "The current manifest's signature does not verify; it was not merged.");
    }
    yyjson_doc* parsed = yyjson_read(reinterpret_cast<const char*>(ch.body.data()), ch.body.size(), 0);
    if (!parsed) return fail<Channel>("PUBLISH.MANIFEST_MALFORMED", "The current manifest is not JSON.");
    ch.doc = MutDoc(yyjson_doc_mut_copy(parsed, nullptr));
    yyjson_doc_free(parsed);
    yyjson_mut_val* root = ch.doc.root();
    if (!yyjson_mut_is_obj(root) || str_of(yyjson_mut_obj_get(root, "schema")) != "nevr-maps-manifest"
        || !yyjson_mut_is_uint(yyjson_mut_obj_get(root, "serial"))) {
        return fail<Channel>("PUBLISH.MANIFEST_MALFORMED", "The current manifest is not a nevr-maps-manifest with a serial.");
    }
    ch.serial = yyjson_mut_get_uint(yyjson_mut_obj_get(root, "serial"));
    ch.expires = std::string(str_of(yyjson_mut_obj_get(root, "expires")));
    ch.channel = std::string(str_of(yyjson_mut_obj_get(root, "channel")));
    ch.body_sha256 = hex_of(sha256_of(ch.body));
    // An equal serial must have equal bytes, and no later serial may exist (audit finding 4).
    const auto kept = store.get(serial_key(ch.serial));
    if (!kept.ok()) return carry<Channel>(kept.diagnostics());
    std::string kept_sig;
    std::vector<u8> kept_body;
    if (!kept.value() || !split_signed_object(kept.value()->bytes, &kept_sig, &kept_body) || kept_body != ch.body) {
        return fail<Channel>("PUBLISH.REPLAY", "The current manifest differs from the kept copy of its serial " + std::to_string(ch.serial) + ".");
    }
    const auto next = store.exists(serial_key(ch.serial + 1));
    if (!next.ok()) return carry<Channel>(next.diagnostics());
    if (next.value()) {
        return fail<Channel>("PUBLISH.REPLAY",
                             "Serial " + std::to_string(ch.serial + 1) + " was already published, so the current manifest is a replay "
                             "(or another publish is half done; re-run it).");
    }
    return ch;
}

std::vector<u8> signed_object_of(const SigningKey& key, std::span<const u8> body, const std::string& trusted_comment) {
    const std::string sig = sign_minisign(key, body, trusted_comment);
    std::vector<u8> object(sig.begin(), sig.end());
    object.insert(object.end(), {'-', '-', '\n'});
    object.insert(object.end(), body.begin(), body.end());
    return object;
}

bool is_precondition(std::span<const Diagnostic> d) {
    return std::any_of(d.begin(), d.end(), [](const Diagnostic& x) { return x.code == "PUBLISH.PRECONDITION"; });
}

struct GuildSet {
    std::vector<std::string> listed, removed;
};

bool names(const std::vector<std::string>& ids, std::string_view id) { return std::find(ids.begin(), ids.end(), id) != ids.end(); }

// The call's guilds plus every guild object already in the bucket: those are the record of who is served, so a copy left
// out would keep its players on an old list that still verifies.
Result<GuildSet> guild_record(BlobStore& store, const ChannelOptions& opts) {
    GuildSet set{opts.guilds, opts.removed_guilds};
    for (const std::string& guild : perf::mutant("guild-removal-unchecked") ? std::vector<std::string>{} : set.removed) {
        const auto object = store.get(guild_manifest_key(guild));
        if (!object.ok()) return carry<GuildSet>(object.diagnostics());
        if (!object.value()) continue;
        const std::optional<u64> listed = listed_guild_serial(object.value()->bytes, guild);
        const auto over = opts.removed_over.find(guild);
        if (!listed || (over != opts.removed_over.end() && over->second == *listed)) continue;
        const std::string serial = std::to_string(*listed);
        return fail<GuildSet>("PUBLISH.GUILD", "The bucket folder lists guild " + guild + " at serial " + serial + " (guilds/" + guild +
                              "/manifest), and this command names it removed without naming that copy: it was listed after the "
                              "removal was decided, so taking it off would empty a list someone else signed. Keep serving it "
                              "(ec_publish --guilds), or take that copy off (ec_publish --removed-guilds " + guild + "@" + serial +
                              "; in the editor, type it in Guild ids and delete it again).", guild);
    }
    if (perf::mutant("guild-folder-ignored")) return set;
    const auto found = store.guild_ids();
    if (!found.ok()) return carry<GuildSet>(found.diagnostics());
    for (const std::string& guild : found.value()) {
        if (names(set.listed, guild) || names(set.removed, guild)) continue;
        if (!is_valid_guild_id(guild)) {
            return fail<GuildSet>("PUBLISH.GUILD", "The bucket folder has guilds/" + guild + "/, which is no guild id nEVR fetches. "
                                                   "Move that folder out of the bucket.", guild);
        }
        const auto object = store.get(guild_manifest_key(guild));
        if (!object.ok()) return carry<GuildSet>(object.diagnostics());
        if (object.value() && is_removed_guild_object(object.value()->bytes, guild)) {
            set.removed.push_back(guild);
            continue;
        }
        return fail<GuildSet>("PUBLISH.GUILD", "The bucket folder serves guild " + guild + " (guilds/" + guild + "/manifest), which this "
                              "command neither lists nor removes, so its players would keep the old list. Add it to the guild ids to "
                              "keep serving it (ec_publish --guilds), or remove it to stop (ec_publish --removed-guilds; in the editor, "
                              "type it in Guild ids and delete it again).", guild);
    }
    return set;
}

// nevr refuses a body over the cap (too_large), and each guild's body is the channel's with its "guild" key added.
Status check_signed_size(std::size_t channel_body_size, const GuildSet& guilds) {
    std::size_t longest_prefix = 0;
    if (!perf::mutant("guild-cap-channel-only")) {
        for (const std::vector<std::string>* list : {&guilds.listed, &guilds.removed}) {
            for (const std::string& guild : *list) longest_prefix = std::max(longest_prefix, guild_prefix(guild).size() - 1);
        }
    }
    if (channel_body_size + longest_prefix <= kManifestCap) return {};
    return fail_status("PUBLISH.MANIFEST_SIZE", longest_prefix == 0 ? "The merged manifest is over the 4 MiB cap."
                                                                    : "The merged manifest is over the 4 MiB cap once a guild's id is added to it.");
}

// Signs and writes the kept per-serial copy (once only), then the channel object last with If-Match.
Status commit(BlobStore& store, const ChannelOptions& opts, Channel& ch, const GuildSet& guilds, PublishReport& report) {
    yyjson_mut_val* root = ch.doc.root();
    const u64 serial = ch.serial + 1;
    const std::string expires = utc_stamp(opts.now + std::chrono::hours(24) * opts.expires_days);
    put_uint(ch.doc.doc, root, "serial", serial);
    put_str(ch.doc.doc, root, "expires", expires);
    std::size_t len = 0;
    char* text = yyjson_mut_write(ch.doc.doc, 0, &len);
    if (!text) return fail_status("PUBLISH.MANIFEST_WRITE", "The merged manifest could not be serialized.");
    const std::vector<u8> body(text, text + len);
    std::free(text);
    if (auto s = check_signed_size(body.size(), guilds); !s.ok()) return s;
    const std::vector<u8> signed_object =
        signed_object_of(opts.key, body, "ec_publish channel:" + opts.channel + " serial:" + std::to_string(serial) + " expires:" + expires);
    if (auto s = store.put(serial_key(serial), signed_object, "application/octet-stream", std::string{}); !s.ok()) return s;
    if (auto s = store.put(kSignedManifestKey, signed_object, "application/octet-stream", ch.etag); !s.ok()) return s;
    ch.body = body;
    ch.serial = serial;
    ch.expires = expires;
    report.serial = serial;
    report.body_sha256 = hex_of(sha256_of(body));
    return {};
}

struct GuildObject {
    std::string guild;
    std::vector<u8> object;
};

// The signed object each listed and each removed guild gets at the channel's current serial.
Result<std::vector<GuildObject>> guild_objects(const ChannelOptions& opts, const Channel& ch, const GuildSet& guilds) {
    std::vector<GuildObject> out;
    const auto add = [&](const std::string& guild, bool removed) -> Status {
        std::optional<std::vector<u8>> body;
        if (removed) body = perf::mutant("guild-removed-keeps-maps") ? guild_body(ch.body, guild) : revoked_guild_body(ch.body, guild);
        else body = perf::mutant("guild-field-missing") ? std::optional<std::vector<u8>>(ch.body) : guild_body(ch.body, guild);
        if (!body) return fail_status("PUBLISH.MANIFEST_MALFORMED", "The channel manifest is not a JSON object; it was not copied for guild " + guild + ".");
        if (body->size() > kManifestCap && !perf::mutant("guild-cap-channel-only"))
            return fail_status("PUBLISH.MANIFEST_SIZE", "Guild " + guild + "'s manifest is over the 4 MiB cap nEVR reads.", guild);
        const std::string comment = "ec_publish channel:" + opts.channel + " guild:" + guild + (removed ? " removed" : "") +
                                    " serial:" + std::to_string(ch.serial) + " expires:" + ch.expires;
        out.push_back({guild, signed_object_of(opts.key, *body, comment)});
        return {};
    };
    for (const std::string& guild : guilds.listed) {
        if (auto s = add(guild, false); !s.ok()) return carry<std::vector<GuildObject>>(s.diagnostics());
    }
    for (const std::string& guild : guilds.removed) {
        if (auto s = add(guild, true); !s.ok()) return carry<std::vector<GuildObject>>(s.diagnostics());
    }
    return out;
}

std::optional<u64> signed_serial(std::span<const u8> object) {
    std::string sig;
    std::vector<u8> body;
    if (!split_signed_object(object, &sig, &body)) return std::nullopt;
    yyjson_doc* doc = yyjson_read(reinterpret_cast<const char*>(body.data()), body.size(), 0);
    yyjson_val* serial = yyjson_obj_get(yyjson_doc_get_root(doc), "serial");
    const std::optional<u64> out = yyjson_is_uint(serial) ? std::optional<u64>(yyjson_get_uint(serial)) : std::nullopt;
    yyjson_doc_free(doc);
    return out;
}

// A guild added back, or taken off, while the channel stays at the serial its old object was signed at: nevr would refuse
// the new bytes at that serial (serial_reuse) and keep the old ones, so the channel needs a new serial.
Result<bool> guilds_need_new_serial(BlobStore& store, const ChannelOptions& opts, const Channel& ch, const GuildSet& guilds) {
    if (!ch.exists || perf::mutant("guild-removed-same-serial")) return false;
    auto targets = guild_objects(opts, ch, guilds);
    if (!targets.ok()) return carry<bool>(targets.diagnostics());
    for (const GuildObject& target : targets.value()) {
        const auto current = store.get(guild_manifest_key(target.guild));
        if (!current.ok()) return carry<bool>(current.diagnostics());
        if (!current.value() || current.value()->bytes == target.object) continue;
        const std::optional<u64> serial = signed_serial(current.value()->bytes);
        if (serial && *serial >= ch.serial) return true;
    }
    return false;
}

// Runs after every call, also one that changed nothing, so a guild added since the last publish gets its object at the
// current serial. A serial always signs the same bytes for a guild, so nevr never sees serial_reuse from a rewrite.
Status write_guild_manifests(BlobStore& store, const ChannelOptions& opts, const Channel& ch, const GuildSet& guilds, PublishReport& report) {
    auto targets = guild_objects(opts, ch, guilds);
    if (!targets.ok()) return carry_status(targets.diagnostics());
    for (const auto& [guild, object] : targets.value()) {
        const std::string key = guild_manifest_key(guild);
        const auto current = store.get(key);
        if (!current.ok()) return carry_status(current.diagnostics());
        if (current.value() && current.value()->bytes == object) continue;
        const Status put = store.put(key, object, "application/octet-stream", current.value() ? current.value()->etag : std::string{});
        if (is_precondition(put.diagnostics())) {
            return fail_status("PUBLISH.MANIFEST_RACE", "Another publish wrote guild " + guild + "'s manifest at the same time; publish again.", key);
        }
        if (!put.ok()) return put;
        ++report.guild_manifests_written;
    }
    return {};
}

constexpr std::string_view kFloorMagic = "nevr-maps-floor 1 ";

// The file is one line: "nevr-maps-floor 1 <channel> <serial> <body sha256>". Missing is no floor; anything else is refused.
Result<std::optional<SerialFloor>> read_floor(const std::filesystem::path& file, std::string_view channel) {
    using Floor = std::optional<SerialFloor>;
    std::error_code ec;
    if (!std::filesystem::exists(file, ec)) return Floor{};
    std::vector<u8> bytes;
    const u64 size = std::filesystem::file_size(file, ec);
    if (ec || size > 256 || !read_range(file, 0, size, &bytes)) {
        return fail<Floor>("PUBLISH.FLOOR", "The serial floor file could not be read.", echo::path_utf8(file));
    }
    std::string text(bytes.begin(), bytes.end());
    while (!text.empty() && (text.back() == '\n' || text.back() == '\r')) text.pop_back();
    const std::string prefix = std::string(kFloorMagic) + std::string(channel) + " ";
    SerialFloor floor;
    const std::size_t space = text.rfind(' ');
    if (text.rfind(prefix, 0) != 0 || space == std::string::npos || space < prefix.size()) {
        return fail<Floor>("PUBLISH.FLOOR", "The serial floor file is not a floor for channel '" + std::string(channel) + "'.",
                           echo::path_utf8(file));
    }
    const std::string serial_text = text.substr(prefix.size(), space - prefix.size());
    floor.body_sha256 = text.substr(space + 1);
    floor.serial = std::strtoull(serial_text.c_str(), nullptr, 10);
    if (serial_text.empty() || serial_text.find_first_not_of("0123456789") != std::string::npos || floor.serial == 0
        || floor.body_sha256.size() != 64 || floor.body_sha256.find_first_not_of("0123456789abcdef") != std::string::npos) {
        return fail<Floor>("PUBLISH.FLOOR", "The serial floor file is damaged.", echo::path_utf8(file));
    }
    return Floor{std::move(floor)};
}

Status write_floor(const std::filesystem::path& file, std::string_view channel, const PublishReport& report) {
    const std::string line = std::string(kFloorMagic) + std::string(channel) + " " + std::to_string(report.serial) + " " + report.body_sha256 + "\n";
    std::filesystem::path temp = file;
    temp += ".tmp";
    bool            written = false;
    std::error_code ec;
    // A Credential Manager key's floor lives in <settings root>\publish_floors, which nothing else makes.
    std::filesystem::create_directories(file.parent_path(), ec);
    {
        File out(temp, L"wb");
        written = out && std::fwrite(line.data(), 1, line.size(), out.f) == line.size() && std::fflush(out.f) == 0;
    }
    if (written) std::filesystem::rename(temp, file, ec);
    if (!written || ec) {
        std::filesystem::remove(temp, ec);
        return fail_status("PUBLISH.FLOOR_WRITE", "The channel is at serial " + std::to_string(report.serial)
                           + ", but the serial floor file could not be written; nothing else failed.", echo::path_utf8(file));
    }
    return {};
}

// The bucket is untrusted: it may not go below what this publisher already signed or saw.
Status check_floor(const std::optional<SerialFloor>& floor, const Channel& ch) {
    if (!floor) return {};
    if (!ch.exists || ch.serial < floor->serial) {
        return fail_status("PUBLISH.SERIAL_DOWN", "The bucket is at serial " + std::to_string(ch.exists ? ch.serial : 0)
                           + ", below serial " + std::to_string(floor->serial) + " that this publisher already signed or saw: it was "
                           "restored or replaced. Restore the newest manifests, or delete the floor file to accept the bucket as it is.");
    }
    if (ch.serial == floor->serial && ch.body_sha256 != floor->body_sha256) {
        return fail_status("PUBLISH.SERIAL_REUSE", "Serial " + std::to_string(ch.serial) + " in the bucket is not the manifest this "
                           "publisher signed or saw at that serial.");
    }
    return {};
}

enum class Needs { Channel, MayCreate };

// Runs mutate over a freshly loaded channel and commits when it changed something, retrying an If-Match refusal.
Result<PublishReport> update_channel(const ChannelOptions& opts, Needs needs,
                                     const std::function<Result<bool>(Channel&, PublishReport&)>& mutate) {
    if (!opts.store) return fail<PublishReport>("PUBLISH.ARGS", "No blob store was given.");
    if (!is_valid_channel(opts.channel)) {
        return fail<PublishReport>("PUBLISH.ARGS", "The channel must match [a-z0-9][a-z0-9.-]{0,63}.", opts.channel);
    }
    if (opts.expires_days == 0 || opts.expires_days > 3650) {
        return fail<PublishReport>("PUBLISH.ARGS", "expires_days must be 1 to 3650; 0 would sign an already expired manifest.");
    }
    std::vector<std::string> every_guild = opts.guilds;
    every_guild.insert(every_guild.end(), opts.removed_guilds.begin(), opts.removed_guilds.end());
    if (auto s = check_guild_ids(every_guild); !s.ok()) return carry<PublishReport>(s.diagnostics());
    std::optional<SerialFloor> floor;
    if (!opts.floor_file.empty()) {
        auto read = read_floor(opts.floor_file, opts.channel);
        if (!read.ok()) return carry<PublishReport>(read.diagnostics());
        floor = std::move(read.value());
    }
    const std::string public_key = public_key_line(opts.key);
    const auto finish = [&](PublishReport& report, const Channel& ch, const GuildSet& guilds) -> Result<PublishReport> {
        if (!opts.floor_file.empty() && report.serial > 0) {
            if (auto s = write_floor(opts.floor_file, opts.channel, report); !s.ok()) return carry<PublishReport>(s.diagnostics());
        }
        if (auto s = write_guild_manifests(*opts.store, opts, ch, guilds, report); !s.ok()) return carry<PublishReport>(s.diagnostics());
        report.listed_guilds = guilds.listed.size();
        report.removed_guilds = guilds.removed.size();
        return report;
    };
    PublishReport report;
    for (int attempt = 0; attempt < kManifestAttempts; ++attempt) {
        auto ch = load_channel(*opts.store, public_key, opts.rotate_from, opts.channel);
        if (!ch.ok()) return carry<PublishReport>(ch.diagnostics());
        if (auto s = check_floor(floor, ch.value()); !s.ok()) return carry<PublishReport>(s.diagnostics());
        if (needs == Needs::Channel && ch.value().channel.empty()) {
            return fail<PublishReport>("PUBLISH.NO_CHANNEL", ch.value().exists
                                           ? "The bucket's manifest names no channel (an older publisher wrote it); run init --channel first."
                                           : "The bucket has no channel yet; run init --channel <name> first.");
        }
        if (!ch.value().channel.empty() && ch.value().channel != opts.channel) {
            return fail<PublishReport>("PUBLISH.WRONG_CHANNEL", "The bucket holds channel '" + ch.value().channel + "', not '" + opts.channel + "'.");
        }
        const auto guilds = guild_record(*opts.store, opts);
        if (!guilds.ok()) return carry<PublishReport>(guilds.diagnostics());
        const auto changed = mutate(ch.value(), report);
        if (!changed.ok()) return carry<PublishReport>(changed.diagnostics());
        bool sign = changed.value();
        if (!sign) {
            const auto stale = guilds_need_new_serial(*opts.store, opts, ch.value(), guilds.value());
            if (!stale.ok()) return carry<PublishReport>(stale.diagnostics());
            sign = stale.value();
        }
        if (!sign) {
            report.serial = ch.value().serial;
            report.body_sha256 = ch.value().body_sha256;
            return finish(report, ch.value(), guilds.value());
        }
        const Status s = commit(*opts.store, opts, ch.value(), guilds.value(), report);
        if (s.ok()) {
            report.manifest_written = true;
            return finish(report, ch.value(), guilds.value());
        }
        if (!is_precondition(s.diagnostics())) return carry<PublishReport>(s.diagnostics());
    }
    return fail<PublishReport>("PUBLISH.MANIFEST_RACE", "The manifest changed under three attempts in a row; nothing was signed over it.");
}

// Moves the entries of `id` (one platform, or all when platform is empty) into retired["<id>/<platform>"].
bool retire(yyjson_mut_doc* doc, yyjson_mut_val* root, std::string_view id, std::string_view platform) {
    yyjson_mut_val* maps = yyjson_mut_obj_get(root, "maps");
    const std::string id_text(id);
    yyjson_mut_val* entry = yyjson_mut_obj_get(maps, id_text.c_str());
    yyjson_mut_val* platforms = yyjson_mut_obj_get(entry, "platforms");
    if (!yyjson_mut_is_obj(platforms)) return false;
    std::vector<std::pair<std::string, std::string>> gone;
    yyjson_mut_val* pkey;
    yyjson_mut_obj_iter it = yyjson_mut_obj_iter_with(platforms);
    while ((pkey = yyjson_mut_obj_iter_next(&it)) != nullptr) {
        if (!platform.empty() && str_of(pkey) != platform) continue;
        gone.emplace_back(std::string(str_of(pkey)), std::string(str_of(yyjson_mut_obj_get(yyjson_mut_obj_iter_get_val(pkey), "version"))));
    }
    if (gone.empty()) return false;
    yyjson_mut_val* retired = object_at(doc, root, "retired");
    for (const auto& [name, version] : gone) {
        yyjson_mut_obj_remove_key(platforms, name.c_str());
        put_str(doc, retired, (id_text + "/" + name).c_str(), version);
    }
    if (yyjson_mut_obj_size(platforms) == 0) yyjson_mut_obj_remove_key(maps, id_text.c_str());
    return true;
}

Status upload(BlobStore& store, const Piece& piece, PublishReport& report, std::vector<u8>& buffer) {
    const std::string key = blob_key(piece.sha256);
    const auto present = store.exists(key);
    if (!present.ok()) return carry_status(present.diagnostics());
    if (present.value()) {
        ++report.skipped;
        return {};
    }
    if (!read_range(piece.file, piece.offset, piece.size, &buffer) || hex_of(sha256_of(buffer)) != piece.sha256) {
        return fail_status("PUBLISH.PIECE_CHANGED", "A piece's bytes changed after the split; nothing more was uploaded.", piece.sha256);
    }
    if (auto s = store.put(key, buffer, "application/octet-stream", std::nullopt); !s.ok()) return s;
    ++report.uploaded;
    report.uploaded_bytes += piece.size;
    return {};
}

u64 parse_hash(std::string_view s) {
    if (s.size() > 2 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) s.remove_prefix(2);
    return std::strtoull(std::string(s).c_str(), nullptr, 16);
}

// Script hashes that other ids in the channel already ship (audit finding 10: whichever registers first would win).
Result<std::map<u64, std::string>> other_scripts(BlobStore& store, yyjson_mut_val* maps, std::string_view own_id) {
    using Holders = std::map<u64, std::string>;
    Holders hashes;
    yyjson_mut_val *key, *entry;
    yyjson_mut_obj_iter it = yyjson_mut_obj_iter_with(maps);
    while ((key = yyjson_mut_obj_iter_next(&it)) != nullptr) {
        entry = yyjson_mut_obj_iter_get_val(key);
        if (str_of(key) == own_id) continue;
        yyjson_mut_val *pkey, *platform;
        yyjson_mut_obj_iter pit = yyjson_mut_obj_iter_with(yyjson_mut_obj_get(entry, "platforms"));
        while ((pkey = yyjson_mut_obj_iter_next(&pit)) != nullptr) {
            platform = yyjson_mut_obj_iter_get_val(pkey);
            const auto sha = str_of(yyjson_mut_obj_get(yyjson_mut_obj_get(platform, "index"), "sha256"));
            const auto index = store.get(blob_key(sha));
            if (!index.ok()) return carry<Holders>(index.diagnostics());
            if (!index.value()) {
                return fail<Holders>("PUBLISH.CHANNEL_BROKEN", "A map the manifest pins has no index blob.", std::string(str_of(key)));
            }
            yyjson_doc* doc = yyjson_read(reinterpret_cast<const char*>(index.value()->bytes.data()), index.value()->bytes.size(), 0);
            yyjson_val* members = yyjson_obj_get(yyjson_doc_get_root(doc), "members");
            yyjson_val* m;
            yyjson_arr_iter mit = yyjson_arr_iter_with(members);
            while ((m = yyjson_arr_iter_next(&mit)) != nullptr) {
                const char* role = yyjson_get_str(yyjson_obj_get(m, "role"));
                const char* hash = yyjson_get_str(yyjson_obj_get(m, "hash"));
                if (role && hash && std::string_view(role) == "script") hashes.emplace(parse_hash(hash), std::string(str_of(key)));
            }
            yyjson_arr_iter rit = yyjson_arr_iter_with(yyjson_obj_get(yyjson_doc_get_root(doc), "rekeyed"));
            while ((m = yyjson_arr_iter_next(&rit)) != nullptr) {
                if (const char* hash = yyjson_get_str(yyjson_obj_get(m, "hash"))) hashes.emplace(parse_hash(hash), std::string(str_of(key)));
            }
            yyjson_doc_free(doc);
        }
    }
    return hashes;
}

// The packages of one version on both platforms come from one map document (§6.5).
Status check_source(BlobStore& store, yyjson_mut_val* maps, const Split& split) {
    yyjson_mut_val *pkey, *platform;
    yyjson_mut_obj_iter it = yyjson_mut_obj_iter_with(yyjson_mut_obj_get(yyjson_mut_obj_get(maps, split.id.c_str()), "platforms"));
    while ((pkey = yyjson_mut_obj_iter_next(&it)) != nullptr) {
        platform = yyjson_mut_obj_iter_get_val(pkey);
        if (str_of(pkey) == split.platform || str_of(yyjson_mut_obj_get(platform, "version")) != split.version) continue;
        const auto index = store.get(blob_key(str_of(yyjson_mut_obj_get(yyjson_mut_obj_get(platform, "index"), "sha256"))));
        if (!index.ok()) return carry_status(index.diagnostics());
        if (!index.value()) return fail_status("PUBLISH.CHANNEL_BROKEN", "A map the manifest pins has no index blob.", split.id);
        yyjson_doc* doc = yyjson_read(reinterpret_cast<const char*>(index.value()->bytes.data()), index.value()->bytes.size(), 0);
        const char* other = yyjson_get_str(yyjson_obj_get(yyjson_doc_get_root(doc), "source_sha256"));
        const bool same = other && split.source_sha256 == other;
        yyjson_doc_free(doc);
        if (!same) {
            return fail_status("PUBLISH.SOURCE_MISMATCH", "Version " + split.version + " on " + std::string(str_of(pkey))
                               + " was built from another map document; export both platforms from the same save.", split.id);
        }
    }
    return {};
}

class BothStockLists final : public StockList {
public:
    BothStockLists(const StockList& a, const StockList& b) : a_(a), b_(b) {}
    bool has_key(u64 t, u64 n) const override { return a_.has_key(t, n) || b_.has_key(t, n); }
    bool has_bytes(const Sha256& s) const override { return a_.has_bytes(s) || b_.has_bytes(s); }
    bool has_script_hash(u64 h) const override { return a_.has_script_hash(h) || b_.has_script_hash(h); }
    bool has_script_file(const Sha256& s) const override { return a_.has_script_file(s) || b_.has_script_file(s); }
    std::optional<u64> find_stock_block(std::span<const u8> bytes) const override {
        if (const std::optional<u64> hit = a_.find_stock_block(bytes)) return hit;
        return b_.find_stock_block(bytes);
    }
private:
    const StockList& a_;
    const StockList& b_;
};

bool is_sha_hex(std::string_view s) { return s.size() == 64 && s.find_first_not_of("0123456789abcdef") == std::string_view::npos; }


}  // namespace

std::optional<std::vector<u8>> revoked_guild_body(std::span<const u8> channel_body, std::string_view guild) {
    yyjson_doc* parsed = yyjson_read(reinterpret_cast<const char*>(channel_body.data()), channel_body.size(), 0);
    if (!parsed) return std::nullopt;
    MutDoc doc(yyjson_doc_mut_copy(parsed, nullptr));
    yyjson_doc_free(parsed);
    if (!yyjson_mut_is_obj(doc.root())) return std::nullopt;
    yyjson_mut_obj_put(doc.root(), yyjson_mut_strcpy(doc.doc, "maps"), yyjson_mut_obj(doc.doc));
    std::size_t len = 0;
    char* text = yyjson_mut_write(doc.doc, 0, &len);
    if (!text) return std::nullopt;
    const std::vector<u8> body(text, text + len);
    std::free(text);
    return guild_body(body, guild);
}

bool is_removed_guild_object(std::span<const u8> signed_object, std::string_view guild) {
    std::string sig;
    std::vector<u8> body;
    if (!split_signed_object(signed_object, &sig, &body)) return false;
    constexpr std::string_view kTrusted = "\ntrusted comment: ";
    const std::size_t at = sig.find(kTrusted);
    if (at == std::string::npos) return false;
    const std::size_t start = at + kTrusted.size();
    const std::string_view comment = std::string_view(sig).substr(start, sig.find('\n', start) - start);
    return comment.find(" guild:" + std::string(guild) + " removed ") != std::string_view::npos && lists_no_maps(body);
}

std::optional<u64> listed_guild_serial(std::span<const u8> signed_object, std::string_view guild) {
    if (is_removed_guild_object(signed_object, guild)) return std::nullopt;
    return signed_serial(signed_object);
}

bool lists_no_maps(std::span<const u8> guild_body) {
    yyjson_doc* doc = yyjson_read(reinterpret_cast<const char*>(guild_body.data()), guild_body.size(), 0);
    yyjson_val* maps = yyjson_obj_get(yyjson_doc_get_root(doc), "maps");
    const bool empty = yyjson_is_obj(maps) && yyjson_obj_size(maps) == 0;
    yyjson_doc_free(doc);
    return empty;
}

Result<PublishReport> publish(const ChannelOptions& opts, std::span<const std::filesystem::path> packages, const StockList& pc_stock,
                              const StockList* quest_stock, const std::filesystem::path& scratch_dir, const PieceRule& rule) {
    if (packages.empty()) return fail<PublishReport>("PUBLISH.ARGS", "No .nevrmap was given.");
    std::vector<Split> splits;
    std::set<std::pair<std::string, std::string>> seen;
    for (std::size_t i = 0; i < packages.size(); ++i) {
        const bool quest = echo::path_utf8(packages[i].filename()).find("." + std::string(nevrmap::kPlatformQuest) + ".") != std::string::npos;
        if (quest && !quest_stock) {
            return fail<PublishReport>("PUBLISH.ARGS", "A Quest package needs the Quest stock list as well as the PC one.", echo::path_utf8(packages[i]));
        }
        const BothStockLists both(pc_stock, quest_stock ? *quest_stock : pc_stock);
        auto split = split_nevrmap(packages[i], quest ? static_cast<const StockList&>(both) : pc_stock, scratch_dir / std::to_string(i), rule,
                                   quest ? quest_stock : &pc_stock);
        if (!split.ok()) return carry<PublishReport>(split.diagnostics());
        if ((split.value().platform == nevrmap::kPlatformQuest) != quest) {
            return fail<PublishReport>("PUBLISH.ARGS", "The file name must be <id>.<platform>.nevrmap, matching package.json.", echo::path_utf8(packages[i]));
        }
        if (!seen.insert({split.value().id, split.value().platform}).second) {
            return fail<PublishReport>("PUBLISH.DUPLICATE", "Two packages are the same map and platform.", echo::path_utf8(packages[i]));
        }
        splits.push_back(std::move(split.value()));
    }
    std::vector<u8> buffer;
    return update_channel(opts, Needs::Channel, [&](Channel& ch, PublishReport& report) -> Result<bool> {
        yyjson_mut_doc* doc = ch.doc.doc;
        yyjson_mut_val* root = ch.doc.root();
        yyjson_mut_val* maps = object_at(doc, root, "maps");
        yyjson_mut_val* revoked_ids = yyjson_mut_obj_get(root, "revoked_ids");
        yyjson_mut_val* revoked_sha = yyjson_mut_obj_get(root, "revoked_sha256");
        yyjson_mut_val* retired = yyjson_mut_obj_get(root, "retired");
        std::vector<const Split*> changed;
        for (const Split& split : splits) {
            if (array_has(revoked_ids, split.id)) {
                return fail<bool>("PUBLISH.REVOKED", "The channel has revoked this map id.", split.id);
            }
            std::vector<std::string_view> shas = {split.index_sha256};
            for (const auto& s : split.member_sha256) shas.push_back(s);
            for (const auto& p : split.pieces) shas.push_back(p.sha256);
            for (const auto sha : shas) {
                if (array_has(revoked_sha, sha)) return fail<bool>("PUBLISH.REVOKED", "The channel has revoked one of this map's sha256.", std::string(sha));
            }
            const auto version = dotted(split.version);
            if (!version) return fail<bool>("PUBLISH.VERSION", "The version is not dotted numerics.", split.version);
            yyjson_mut_val* current = yyjson_mut_obj_get(yyjson_mut_obj_get(yyjson_mut_obj_get(maps, split.id.c_str()), "platforms"),
                                                         split.platform.c_str());
            if (current) {
                const auto old = dotted(str_of(yyjson_mut_obj_get(current, "version")));
                const int order = old ? compare_versions(*version, *old) : 1;
                const bool same_index = str_of(yyjson_mut_obj_get(yyjson_mut_obj_get(current, "index"), "sha256")) == split.index_sha256;
                if (order == 0 && same_index) continue;   // an unchanged re-publish, or a retry after a lost response (audit 13)
                if (order == 0) {
                    return fail<bool>("PUBLISH.VERSION_REUSE", "Version " + split.version + " is already published with another index; "
                                      "bump the version.", split.id);
                }
                if (order < 0) {
                    return fail<bool>("PUBLISH.VERSION_DOWN", "Version " + split.version + " is not above the published "
                                      + std::string(str_of(yyjson_mut_obj_get(current, "version"))) + ".", split.id);
                }
            }
            // Players keep a version floor per (id, platform) after the entry is gone, so a re-listed id must go above it.
            const std::string retired_key = split.id + "/" + split.platform;
            if (const std::string_view last = str_of(yyjson_mut_obj_get(retired, retired_key.c_str())); !current && !last.empty()) {
                const auto old = dotted(last);
                if (old && compare_versions(*version, *old) <= 0) {
                    return fail<bool>("PUBLISH.VERSION_DOWN", "Version " + split.version + " is not above " + std::string(last)
                                      + ", the last version published before this map was removed.", split.id);
                }
            }
            if (!split.script_hashes.empty()) {
                const auto others = other_scripts(*opts.store, maps, split.id);
                if (!others.ok()) return carry<bool>(others.diagnostics());
                for (const u64 h : split.script_hashes) {
                    if (const auto holder = others.value().find(h); holder != others.value().end()) {
                        return fail<bool>("PUBLISH.SCRIPT_HASH_TAKEN", "Map '" + holder->second + "' already ships this script hash.",
                                          split.id + " 0x" + std::to_string(h));
                    }
                }
            }
            if (auto s = check_source(*opts.store, maps, split); !s.ok()) return carry<bool>(s.diagnostics());
            changed.push_back(&split);
        }
        if (changed.empty()) return false;

        std::unordered_set<std::string> sent;
        for (const Split* split : changed) {
            for (const Piece& piece : split->pieces) {
                if (!sent.insert(piece.sha256).second) continue;
                if (auto s = upload(*opts.store, piece, report, buffer); !s.ok()) return carry<bool>(s.diagnostics());
            }
            if (split->thumbnail && sent.insert(split->thumbnail->sha256).second) {
                if (auto s = upload(*opts.store, *split->thumbnail, report, buffer); !s.ok()) return carry<bool>(s.diagnostics());
            }
            const std::string key = blob_key(split->index_sha256);
            const auto present = opts.store->exists(key);
            if (!present.ok()) return carry<bool>(present.diagnostics());
            if (present.value()) {
                ++report.skipped;
            } else {
                const std::span<const u8> index(reinterpret_cast<const u8*>(split->index_json.data()), split->index_json.size());
                if (auto s = opts.store->put(key, index, "application/json", std::nullopt); !s.ok()) return carry<bool>(s.diagnostics());
                ++report.uploaded;
                report.uploaded_bytes += index.size();
            }
        }
        for (const Split* split : changed) {
            if (yyjson_mut_is_obj(retired)) yyjson_mut_obj_remove_key(retired, (split->id + "/" + split->platform).c_str());
            yyjson_mut_val* entry = object_at(doc, maps, split->id.c_str());
            put_str(doc, entry, "title", split->title);
            put_str(doc, entry, "author", split->author);
            if (split->thumbnail) {
                yyjson_mut_obj_put(entry, yyjson_mut_strcpy(doc, "thumbnail"), pin(doc, split->thumbnail->sha256, split->thumbnail->size));
            }
            yyjson_mut_val* platform = yyjson_mut_obj(doc);
            put_str(doc, platform, "version", split->version);
            yyjson_mut_obj_put(platform, yyjson_mut_strcpy(doc, "index"), pin(doc, split->index_sha256, split->index_json.size()));
            put_str(doc, platform, "level", split->level);
            put_str(doc, platform, "level_name", split->level_name);
            put_str(doc, platform, "game_build", split->game_build);
            put_uint(doc, platform, "bytes", split->bytes);
            put_uint(doc, platform, "scripts", split->script_hashes.size());
            yyjson_mut_obj_put(object_at(doc, entry, "platforms"), yyjson_mut_strcpy(doc, split->platform.c_str()), platform);
        }
        return true;
    });
}

Result<PublishReport> revoke(const ChannelOptions& opts, std::string_view id_or_sha256) {
    const bool sha = is_sha_hex(id_or_sha256);
    if (!sha && !nevrmap::is_valid_map_id(id_or_sha256)) {
        return fail<PublishReport>("PUBLISH.ARGS", "revoke takes a map id or a 64-hex lowercase sha256.", std::string(id_or_sha256));
    }
    return update_channel(opts, Needs::Channel, [&](Channel& ch, PublishReport&) -> Result<bool> {
        yyjson_mut_val* root = ch.doc.root();
        yyjson_mut_val* list = yyjson_mut_obj_get(root, sha ? "revoked_sha256" : "revoked_ids");
        if (!yyjson_mut_is_arr(list)) {
            list = yyjson_mut_arr(ch.doc.doc);
            yyjson_mut_obj_put(root, yyjson_mut_strcpy(ch.doc.doc, sha ? "revoked_sha256" : "revoked_ids"), list);
        }
        const bool unlisted = !sha && retire(ch.doc.doc, root, id_or_sha256, {});
        if (array_has(list, id_or_sha256)) return unlisted;
        yyjson_mut_arr_append(list, yyjson_mut_strncpy(ch.doc.doc, id_or_sha256.data(), id_or_sha256.size()));
        return true;
    });
}

Result<PublishReport> remove_map(const ChannelOptions& opts, std::string_view id, std::string_view platform) {
    if (!nevrmap::is_valid_map_id(id)) return fail<PublishReport>("PUBLISH.ARGS", "remove takes a map id.", std::string(id));
    if (!platform.empty() && platform != nevrmap::kPlatformPc && platform != nevrmap::kPlatformQuest) {
        return fail<PublishReport>("PUBLISH.ARGS", "The platform is windows-x86_64 or android-arm64.", std::string(platform));
    }
    return update_channel(opts, Needs::Channel, [&](Channel& ch, PublishReport&) -> Result<bool> {
        if (!retire(ch.doc.doc, ch.doc.root(), id, platform)) {
            return fail<bool>("PUBLISH.NOT_LISTED", "The channel does not list this map on that platform.", std::string(id));
        }
        return true;
    });
}

Result<PublishReport> init_channel(const ChannelOptions& opts) {
    return update_channel(opts, Needs::MayCreate, [&](Channel& ch, PublishReport&) -> Result<bool> {
        if (!ch.exists) return true;
        if (ch.channel == opts.channel) return false;
        put_str(ch.doc.doc, ch.doc.root(), "channel", opts.channel);
        return true;
    });
}

Result<PublishReport> refresh(const ChannelOptions& opts) {
    return update_channel(opts, Needs::Channel, [](Channel&, PublishReport&) -> Result<bool> { return true; });
}

bool is_valid_channel(std::string_view channel) {
    if (channel.empty() || channel.size() > 64) return false;
    const auto lower_digit = [](char c) { return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9'); };
    if (!lower_digit(channel.front())) return false;
    return std::all_of(channel.begin(), channel.end(), [&](char c) { return lower_digit(c) || c == '.' || c == '-'; });
}

bool is_valid_version(std::string_view version) { return dotted(version).has_value(); }

std::filesystem::path default_floor_file(const std::filesystem::path& key_file, std::string_view channel) {
    std::filesystem::path out = key_file;
    out += "." + std::string(channel) + ".floor";
    return out;
}

Status carry_floor(const std::filesystem::path& from, const std::filesystem::path& to, std::string_view channel) {
    if (from.empty() || to.empty() || from == to) return {};
    auto source = read_floor(from, channel);
    if (!source.ok()) return Status(std::vector<Diagnostic>(source.diagnostics().begin(), source.diagnostics().end()));
    if (!source.value()) return {};
    auto target = read_floor(to, channel);
    if (!target.ok()) return Status(std::vector<Diagnostic>(target.diagnostics().begin(), target.diagnostics().end()));
    if (target.value() && target.value()->serial >= source.value()->serial) return {};
    PublishReport floor;
    floor.serial = source.value()->serial;
    floor.body_sha256 = source.value()->body_sha256;
    return write_floor(to, channel, floor);
}

Result<VerifyReport> verify_channel(BlobStore& store, std::string_view public_key, std::string_view channel,
                                    std::chrono::system_clock::time_point now) {
    auto ch = load_channel(store, public_key, std::nullopt, channel);
    if (!ch.ok()) return carry<VerifyReport>(ch.diagnostics());
    if (!ch.value().exists) return fail<VerifyReport>("PUBLISH.NOTHING", "The channel has no manifest.");
    if (ch.value().channel != channel) {
        return fail<VerifyReport>(ch.value().channel.empty() ? "PUBLISH.NO_CHANNEL" : "PUBLISH.WRONG_CHANNEL",
                                  "The manifest's channel is '" + ch.value().channel + "', not '" + std::string(channel) + "'.");
    }
    VerifyReport report{ch.value().serial, ch.value().expires, 0};
    const auto expires = parse_utc_stamp(ch.value().expires);
    if (!expires || *expires <= now) {
        return fail<VerifyReport>("PUBLISH.EXPIRED", "The channel manifest expired at " + ch.value().expires + "; run refresh.");
    }
    std::vector<u8> bytes;
    std::unordered_set<std::string> checked;
    const auto check = [&](std::string_view sha, u64 size) -> Status {
        if (!checked.insert(std::string(sha)).second) return {};
        const auto object = store.get(blob_key(sha));
        if (!object.ok()) return carry_status(object.diagnostics());
        if (!object.value() || object.value()->bytes.size() != size || hex_of(sha256_of(object.value()->bytes)) != sha) {
            return fail_status("PUBLISH.BLOB_BAD", "A blob the manifest reaches is missing or does not hash to its name.", std::string(sha));
        }
        bytes = std::move(object.value()->bytes);
        ++report.blobs_checked;
        return {};
    };
    yyjson_mut_val *key, *map;
    yyjson_mut_obj_iter it = yyjson_mut_obj_iter_with(yyjson_mut_obj_get(ch.value().doc.root(), "maps"));
    while ((key = yyjson_mut_obj_iter_next(&it)) != nullptr) {
        map = yyjson_mut_obj_iter_get_val(key);
        if (yyjson_mut_val* thumb = yyjson_mut_obj_get(map, "thumbnail")) {
            if (auto s = check(str_of(yyjson_mut_obj_get(thumb, "sha256")), yyjson_mut_get_uint(yyjson_mut_obj_get(thumb, "size"))); !s.ok()) {
                return carry<VerifyReport>(s.diagnostics());
            }
        }
        yyjson_mut_val *pkey, *platform;
        yyjson_mut_obj_iter pit = yyjson_mut_obj_iter_with(yyjson_mut_obj_get(map, "platforms"));
        while ((pkey = yyjson_mut_obj_iter_next(&pit)) != nullptr) {
            platform = yyjson_mut_obj_iter_get_val(pkey);
            yyjson_mut_val* index = yyjson_mut_obj_get(platform, "index");
            if (auto s = check(str_of(yyjson_mut_obj_get(index, "sha256")), yyjson_mut_get_uint(yyjson_mut_obj_get(index, "size"))); !s.ok()) {
                return carry<VerifyReport>(s.diagnostics());
            }
            yyjson_doc* doc = yyjson_read(reinterpret_cast<const char*>(bytes.data()), bytes.size(), 0);
            if (!doc) return fail<VerifyReport>("PUBLISH.BLOB_BAD", "A package index is not JSON.", std::string(str_of(key)));
            std::vector<std::pair<std::string, u64>> pieces;
            yyjson_val *m, *p;
            yyjson_arr_iter mit = yyjson_arr_iter_with(yyjson_obj_get(yyjson_doc_get_root(doc), "members"));
            while ((m = yyjson_arr_iter_next(&mit)) != nullptr) {
                yyjson_arr_iter ppit = yyjson_arr_iter_with(yyjson_obj_get(m, "pieces"));
                while ((p = yyjson_arr_iter_next(&ppit)) != nullptr) {
                    const char* sha = yyjson_get_str(yyjson_obj_get(p, "sha256"));
                    pieces.emplace_back(sha ? sha : "", yyjson_get_uint(yyjson_obj_get(p, "size")));
                }
            }
            yyjson_doc_free(doc);
            for (const auto& [sha, size] : pieces) {
                if (auto s = check(sha, size); !s.ok()) return carry<VerifyReport>(s.diagnostics());
            }
        }
    }
    return report;
}

}  // namespace echo::publish
