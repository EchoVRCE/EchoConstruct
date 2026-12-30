#include "map_manifest.hpp"

#include <algorithm>
#include <charconv>
#include <iterator>
#include <memory>
#include <utility>

#include <echo/distribution/kfclvl_format.hpp>

namespace echo::maploader {
namespace {

bool g_accept_any_platform = false;   // only the loader-loads-android must-fail sets it

struct Json {
    enum class Kind { Null, Bool, Number, String, Array, Object };
    Kind                                     kind = Kind::Null;
    bool                                     boolean = false;
    std::string                              text;   // string value, or the number's spelling
    std::vector<Json>                        items;
    std::vector<std::pair<std::string, Json>> fields;

    const Json* get(std::string_view key) const {
        for (const auto& [k, v] : fields) {
            if (k == key) return &v;
        }
        return nullptr;
    }
};

class JsonParser {
public:
    explicit JsonParser(std::string_view s) : s_(s) {}

    bool parse(Json& out) {
        if (!value(out, 0)) return false;
        skip_ws();
        return pos_ == s_.size();
    }

private:
    static constexpr int kMaxDepth = 32;

    void skip_ws() {
        while (pos_ < s_.size() && (s_[pos_] == ' ' || s_[pos_] == '\t' || s_[pos_] == '\n' ||
                                    s_[pos_] == '\r')) {
            ++pos_;
        }
    }

    bool literal(std::string_view word) {
        if (s_.substr(pos_, word.size()) != word) return false;
        pos_ += word.size();
        return true;
    }

    static void put_utf8(std::string& out, std::uint32_t cp) {
        if (cp < 0x80) {
            out += static_cast<char>(cp);
        } else if (cp < 0x800) {
            out += static_cast<char>(0xC0 | (cp >> 6));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        } else if (cp < 0x10000) {
            out += static_cast<char>(0xE0 | (cp >> 12));
            out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        } else {
            out += static_cast<char>(0xF0 | (cp >> 18));
            out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
            out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        }
    }

    bool hex4(std::uint32_t& out) {
        if (pos_ + 4 > s_.size()) return false;
        out = 0;
        for (int i = 0; i < 4; ++i) {
            const char c = s_[pos_++];
            out <<= 4;
            if (c >= '0' && c <= '9') out |= static_cast<std::uint32_t>(c - '0');
            else if (c >= 'a' && c <= 'f') out |= static_cast<std::uint32_t>(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') out |= static_cast<std::uint32_t>(c - 'A' + 10);
            else return false;
        }
        return true;
    }

    bool string(std::string& out) {
        if (pos_ >= s_.size() || s_[pos_] != '"') return false;
        ++pos_;
        while (pos_ < s_.size()) {
            const char c = s_[pos_++];
            if (c == '"') return true;
            if (static_cast<unsigned char>(c) < 0x20) return false;
            if (c != '\\') {
                out += c;
                continue;
            }
            if (pos_ >= s_.size()) return false;
            switch (s_[pos_++]) {
                case '"':  out += '"'; break;
                case '\\': out += '\\'; break;
                case '/':  out += '/'; break;
                case 'b':  out += '\b'; break;
                case 'f':  out += '\f'; break;
                case 'n':  out += '\n'; break;
                case 'r':  out += '\r'; break;
                case 't':  out += '\t'; break;
                case 'u': {
                    std::uint32_t cp = 0;
                    if (!hex4(cp)) return false;
                    if (cp >= 0xD800 && cp <= 0xDBFF) {
                        std::uint32_t low = 0;
                        if (!literal("\\u") || !hex4(low) || low < 0xDC00 || low > 0xDFFF) return false;
                        cp = 0x10000 + ((cp - 0xD800) << 10) + (low - 0xDC00);
                    }
                    put_utf8(out, cp);
                    break;
                }
                default: return false;
            }
        }
        return false;
    }

    bool value(Json& out, int depth) {
        if (depth > kMaxDepth) return false;
        skip_ws();
        if (pos_ >= s_.size()) return false;
        const char c = s_[pos_];
        if (c == '{') {
            out.kind = Json::Kind::Object;
            ++pos_;
            skip_ws();
            if (pos_ < s_.size() && s_[pos_] == '}') return ++pos_, true;
            for (;;) {
                skip_ws();
                std::string key;
                if (!string(key)) return false;
                skip_ws();
                if (pos_ >= s_.size() || s_[pos_++] != ':') return false;
                Json child;
                if (!value(child, depth + 1)) return false;
                out.fields.emplace_back(std::move(key), std::move(child));
                skip_ws();
                if (pos_ >= s_.size()) return false;
                if (s_[pos_] == ',') { ++pos_; continue; }
                if (s_[pos_] == '}') return ++pos_, true;
                return false;
            }
        }
        if (c == '[') {
            out.kind = Json::Kind::Array;
            ++pos_;
            skip_ws();
            if (pos_ < s_.size() && s_[pos_] == ']') return ++pos_, true;
            for (;;) {
                Json child;
                if (!value(child, depth + 1)) return false;
                out.items.push_back(std::move(child));
                skip_ws();
                if (pos_ >= s_.size()) return false;
                if (s_[pos_] == ',') { ++pos_; continue; }
                if (s_[pos_] == ']') return ++pos_, true;
                return false;
            }
        }
        if (c == '"') {
            out.kind = Json::Kind::String;
            return string(out.text);
        }
        if (literal("null")) return out.kind = Json::Kind::Null, true;
        if (literal("true")) return out.kind = Json::Kind::Bool, out.boolean = true, true;
        if (literal("false")) return out.kind = Json::Kind::Bool, out.boolean = false, true;

        const std::size_t start = pos_;
        while (pos_ < s_.size() && (s_[pos_] == '-' || s_[pos_] == '+' || s_[pos_] == '.' ||
                                    s_[pos_] == 'e' || s_[pos_] == 'E' ||
                                    (s_[pos_] >= '0' && s_[pos_] <= '9'))) {
            ++pos_;
        }
        if (pos_ == start) return false;
        out.kind = Json::Kind::Number;
        out.text.assign(s_.substr(start, pos_ - start));
        return true;
    }

    std::string_view s_;
    std::size_t      pos_ = 0;
};

bool is_sha256(std::string_view s) noexcept {
    if (s.size() != 64) return false;
    for (char c : s) {
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
    }
    return true;
}

// Reads object fields into typed values and remembers the first problem it met.
class Reader {
public:
    explicit Reader(std::string& error) : error_(error) {}

    bool ok() const noexcept { return error_.empty(); }

    bool fail(std::string why) {
        if (error_.empty()) error_ = std::move(why);
        return false;
    }

    const Json* field(const Json& obj, std::string_view key, Json::Kind kind, std::string_view where) {
        const Json* v = obj.get(key);
        if (v == nullptr || v->kind != kind) {
            fail(std::string(where) + "\"" + std::string(key) + "\" is missing or has the wrong type");
            return nullptr;
        }
        return v;
    }

    std::string text(const Json& obj, std::string_view key, std::string_view where) {
        const Json* v = field(obj, key, Json::Kind::String, where);
        return v ? v->text : std::string();
    }

    std::uint64_t number(const Json& obj, std::string_view key, std::string_view where) {
        const Json* v = field(obj, key, Json::Kind::Number, where);
        if (v == nullptr) return 0;
        std::uint64_t n = 0;
        const char*   end = v->text.data() + v->text.size();
        const auto    r = std::from_chars(v->text.data(), end, n);
        if (r.ec != std::errc() || r.ptr != end) {
            fail(std::string(where) + "\"" + std::string(key) + "\" is not a non-negative integer");
        }
        return n;
    }

    std::uint64_t hash(const Json& obj, std::string_view key, std::string_view where) {
        std::uint64_t h = 0;
        const std::string s = text(obj, key, where);
        if (ok() && !parse_hash16(s, h)) {
            fail(std::string(where) + "\"" + std::string(key) + "\" is not a 16-digit hex hash");
        }
        return h;
    }

    std::string sha(const Json& obj, std::string_view where) {
        std::string s = text(obj, "sha256", where);
        if (ok() && !is_sha256(s)) fail(std::string(where) + "\"sha256\" is not 64 lowercase hex digits");
        return s;
    }

private:
    std::string& error_;
};

bool read_package(Reader& rd, const Json& obj, std::string_view where, PackageInfo& out) {
    out.hash = rd.hash(obj, "package", where);
    const std::uint64_t parts = rd.number(obj, "parts", where);
    const Json* rows = rd.field(obj, "rows", Json::Kind::Array, where);
    if (!rd.ok()) return false;
    if (parts == 0 || parts > 0xFFFF) return rd.fail(std::string(where) + "\"parts\" must be 1..65535");
    out.parts = static_cast<std::uint32_t>(parts);
    for (const Json& r : rows->items) {
        if (r.kind != Json::Kind::Object) return rd.fail(std::string(where) + "a row is not an object");
        ResourceRow row;
        row.type = rd.hash(r, "type", where);
        row.name = rd.hash(r, "name", where);
        row.size = rd.number(r, "size", where);
        row.sha256 = rd.sha(r, where);
        if (!rd.ok()) return false;
        out.rows.push_back(std::move(row));
    }
    if (out.hash == 0) return rd.fail(std::string(where) + "package id is 0");
    if (out.hash == kfclvl::kStockManifestMain || out.hash == kfclvl::kStockManifestAux) {
        return rd.fail(std::string(where) + "package id is a stock boot manifest; mounting it would "
                                            "replace the game's own index");
    }
    return true;
}

bool require_member(Reader& rd, const MapManifest& m, const std::string& path) {
    if (m.member(path) == nullptr) return rd.fail("member \"" + path + "\" is not listed in \"members\"");
    return true;
}

bool require_package_members(Reader& rd, const MapManifest& m, const PackageInfo& p) {
    const std::string dir(kfclvl::kOverlayPlatformDir);
    if (!require_member(rd, m, dir + "manifests/" + hash16(p.hash))) return false;
    for (std::uint32_t i = 0; i < p.parts; ++i) {
        if (!require_member(rd, m, dir + "packages/" + hash16(p.hash) + "_" + std::to_string(i))) {
            return false;
        }
    }
    return true;
}

bool read_adds(Reader& rd, const Json& root, const MapManifest& m, std::optional<PackageInfo>& out) {
    const Json* v = rd.field(root, "adds", Json::Kind::Object, "");
    if (v == nullptr) return false;
    PackageInfo p;
    if (!read_package(rd, *v, "adds: ", p) || !require_package_members(rd, m, p)) return false;
    for (std::size_t i = 1; i < p.rows.size(); ++i) {
        const ResourceRow& a = p.rows[i - 1];
        const ResourceRow& b = p.rows[i];
        if (a.type > b.type || (a.type == b.type && a.name >= b.name)) {
            return rd.fail("adds: rows are not sorted by (type, name) without duplicates");
        }
    }
    out = std::move(p);
    return true;
}

struct CorpusType {
    std::uint64_t hash;
    const char*   name;
};
constexpr CorpusType kCorpusTypes[] = {
#include "../../src/distribution/corpus_type_names.inc"
};
// A changed stock GPU half (an edited level's probes, light UVs, mesh list) ships as an override row too.
constexpr CorpusType kCorpusGpuTypes[] = {
#include "../../src/distribution/corpus_gpu_type_names.inc"
};
constexpr auto kByHash = [](const CorpusType& a, const CorpusType& b) { return a.hash < b.hash; };
static_assert(std::is_sorted(std::begin(kCorpusTypes), std::end(kCorpusTypes), kByHash));
static_assert(std::is_sorted(std::begin(kCorpusGpuTypes), std::end(kCorpusGpuTypes), kByHash));

template <std::size_t N>
bool in_type_table(const CorpusType (&table)[N], std::uint64_t type) noexcept {
    const auto it = std::lower_bound(std::begin(table), std::end(table), type,
                                     [](const CorpusType& t, std::uint64_t h) { return t.hash < h; });
    return it != std::end(table) && it->hash == type;
}

bool is_corpus_type(std::uint64_t type) noexcept {
    return in_type_table(kCorpusTypes, type) || in_type_table(kCorpusGpuTypes, type);
}

// Relies on read_adds having checked the (type, name) order.
bool has_add_row(const PackageInfo& adds, std::uint64_t type, std::uint64_t name) noexcept {
    const auto it = std::lower_bound(adds.rows.begin(), adds.rows.end(), std::pair{type, name},
                                     [](const ResourceRow& r, const std::pair<std::uint64_t, std::uint64_t>& k) {
                                         return r.type < k.first || (r.type == k.first && r.name < k.second);
                                     });
    return it != adds.rows.end() && it->type == type && it->name == name;
}

bool has_add_name(const PackageInfo& adds, std::uint64_t name) noexcept {
    return std::any_of(adds.rows.begin(), adds.rows.end(), [&](const ResourceRow& r) { return r.name == name; });
}

// Both type rows of one stock name share its alias, and no alias answers for two names.
bool aliases_are_one_to_one(std::vector<std::pair<std::uint64_t, std::uint64_t>> name_alias, Reader& rd) {
    std::sort(name_alias.begin(), name_alias.end());
    for (std::size_t i = 1; i < name_alias.size(); ++i) {
        if (name_alias[i].first == name_alias[i - 1].first && name_alias[i].second != name_alias[i - 1].second) {
            return rd.fail("overrides: name " + hash16(name_alias[i].first) + " has two aliases");
        }
    }
    std::sort(name_alias.begin(), name_alias.end(), [](const auto& a, const auto& b) {
        return a.second < b.second || (a.second == b.second && a.first < b.first);
    });
    for (std::size_t i = 1; i < name_alias.size(); ++i) {
        if (name_alias[i].second == name_alias[i - 1].second && name_alias[i].first != name_alias[i - 1].first) {
            return rd.fail("overrides: alias " + hash16(name_alias[i].second) + " answers for two names");
        }
    }
    return true;
}

bool read_overrides(Reader& rd, const Json& root, const PackageInfo& adds,
                    std::vector<kfclvl::format2::OverrideEntry>& out) {
    const Json* list = rd.field(root, "overrides", Json::Kind::Array, "");
    if (list == nullptr) return false;
    if (list->items.size() > kfclvl::format2::kMaxOverrides) {
        return rd.fail("overrides: " + std::to_string(list->items.size()) + " entries, more than " +
                       std::to_string(kfclvl::format2::kMaxOverrides));
    }
    out.reserve(list->items.size());
    std::vector<std::pair<std::uint64_t, std::uint64_t>> name_alias;
    name_alias.reserve(list->items.size());
    for (const Json& item : list->items) {
        if (item.kind != Json::Kind::Object) return rd.fail("overrides: an entry is not an object");
        kfclvl::format2::OverrideEntry e;
        e.type = rd.hash(item, "type", "overrides: ");
        e.name = rd.hash(item, "name", "overrides: ");
        e.alias = rd.hash(item, "alias", "overrides: ");
        if (!rd.ok()) return false;
        const std::string key = hash16(e.type) + ":" + hash16(e.name);
        if (!out.empty()) {
            const kfclvl::format2::OverrideEntry& prev = out.back();
            if (prev.type == e.type && prev.name == e.name) return rd.fail("overrides: " + key + " is listed twice");
            if (prev.type > e.type || (prev.type == e.type && prev.name > e.name)) {
                return rd.fail("overrides: " + key + " is out of (type, name) order");
            }
        }
        if (kfclvl::format2::is_texture_packfile_type(e.type)) {
            return rd.fail("overrides: " + key + " is a texture packfile, which can never be redirected");
        }
        if (!is_corpus_type(e.type)) return rd.fail("overrides: " + key + " has a type that is not a stock type");
        if (e.alias == 0 || e.alias == e.name) return rd.fail("overrides: " + key + " has no alias of its own");
        if (!has_add_row(adds, e.type, e.alias)) {
            return rd.fail("overrides: " + key + " names alias " + hash16(e.alias) + ", which is not an adds row");
        }
        if (has_add_row(adds, e.type, e.name)) return rd.fail("overrides: " + key + " is also an adds row");
        name_alias.emplace_back(e.name, e.alias);
        out.push_back(e);
    }
    return aliases_are_one_to_one(std::move(name_alias), rd);
}

bool read_config_redirects(Reader& rd, const Json& root, const PackageInfo& adds,
                           std::vector<kfclvl::format2::ConfigRedirect>& out) {
    const Json* list = rd.field(root, "config_redirects", Json::Kind::Array, "");
    if (list == nullptr) return false;
    if (list->items.size() > kfclvl::format2::kMaxConfigRedirects) {
        return rd.fail("config_redirects: " + std::to_string(list->items.size()) + " entries, more than " +
                       std::to_string(kfclvl::format2::kMaxConfigRedirects));
    }
    for (const Json& item : list->items) {
        if (item.kind != Json::Kind::Object) return rd.fail("config_redirects: an entry is not an object");
        kfclvl::format2::ConfigRedirect c;
        c.key = rd.hash(item, "key", "config_redirects: ");
        c.alias = rd.hash(item, "alias", "config_redirects: ");
        if (!rd.ok()) return false;
        const std::string key = hash16(c.key);
        if (c.alias == c.key) return rd.fail("config_redirects: " + key + " redirects to itself");
        if (!has_add_name(adds, c.alias)) {
            return rd.fail("config_redirects: " + key + " names alias " + hash16(c.alias) +
                           ", which is not an adds row");
        }
        for (const kfclvl::format2::ConfigRedirect& prev : out) {
            if (prev.key == c.key) return rd.fail("config_redirects: " + key + " is listed twice");
        }
        out.push_back(c);
    }
    return true;
}

constexpr std::size_t kMaxScripts = 1023;   // as many as loader/script-host serves; the game has 567

bool read_level_from(Reader& rd, const Json& row, std::vector<kfclvl::LevelRename>& out) {
    const Json* list = rd.field(row, "level_from", Json::Kind::Array, "scripts: ");
    if (list == nullptr) return false;
    if (list->items.size() > kfclvl::kMaxLevelRenames) return rd.fail("scripts: \"level_from\" has too many entries");
    for (const Json& item : list->items) {
        if (item.kind != Json::Kind::Object) return rd.fail("scripts: a \"level_from\" entry is not an object");
        out.push_back({rd.text(item, "from", "level_from: "), rd.text(item, "to", "level_from: ")});
    }
    return rd.ok();
}

bool read_dll_row(Reader& rd, const Json& row, const MapManifest& m, ScriptInfo& out) {
    const std::string role = rd.text(row, "role", "scripts: ");
    out.size = rd.number(row, "size", "scripts: ");
    if (!rd.ok()) return false;
    if (role != "add" && role != "override") return rd.fail("script role \"" + role + "\" is neither \"add\" nor \"override\"");
    out.is_override = role == "override";
    return require_member(rd, m, std::string(kfclvl::kOverlayScriptsDir) + hash16(out.asset) + ".dll");
}

bool read_script(Reader& rd, const Json& row, const MapManifest& m, ScriptInfo& out) {
    if (row.kind != Json::Kind::Object) return rd.fail("a \"scripts\" entry is not an object");
    out.asset = rd.hash(row, "asset", "scripts: ");
    out.sha256 = rd.sha(row, "scripts: ");
    if (!rd.ok()) return false;
    if (row.get("kind") == nullptr) return read_dll_row(rd, row, m, out);
    const std::string kind = rd.text(row, "kind", "scripts: ");
    if (!rd.ok()) return false;
    if (kind == "program") {
        out.kind = ScriptKind::Program;
        return require_member(rd, m, program_member(out.asset));
    }
    if (kind != "game") return rd.fail("script kind \"" + kind + "\" is neither \"game\" nor \"program\"");
    out.kind = ScriptKind::Game;
    out.source = rd.hash(row, "source", "scripts: ");
    return rd.ok() && read_level_from(rd, row, out.level_from);
}

constexpr std::size_t kUnknownKey = ~std::size_t{0};

// The required order: kManifestKeys' required keys, then the optional submode. engine_limits may sit anywhere among them.
std::size_t known_key_rank(std::string_view key) {
    for (std::size_t k = 0; k < kfclvl::format2::kRequiredManifestKeys; ++k) {
        if (kfclvl::format2::kManifestKeys[k] == key) return k;
    }
    if (key == kfclvl::kSubmodeKey) return kfclvl::format2::kRequiredManifestKeys;
    if (key == kfclvl::kEngineLimitsKey) return kfclvl::format2::kRequiredManifestKeys + 1;
    return kUnknownKey;
}

// Forward tolerance (NEVR 3.4): a later format may append top-level keys, which are skipped and named.
// Known keys keep their order; an unknown key before a known one is refused, so nothing can be
// slipped in among the keys this loader checks.
bool read_key_order(Reader& rd, const Json& root, MapManifest& out) {
    std::size_t last = kUnknownKey;
    bool        engine_limits_seen = false;
    for (const auto& [key, value] : root.fields) {
        const std::size_t rank = known_key_rank(key);
        if (rank == kUnknownKey) {
            out.unknown_keys.push_back(key);
            continue;
        }
        if (!out.unknown_keys.empty()) {
            return rd.fail("\"" + key + "\" follows the unknown key \"" + out.unknown_keys.back() +
                           "\"; unknown keys may only come after every known key");
        }
        // The first LX exporter wrote engine_limits right after loader_max, and those maps must still load.
        if (key == kfclvl::kEngineLimitsKey) {
            if (engine_limits_seen) return rd.fail("\"" + key + "\" is out of order or listed twice");
            engine_limits_seen = true;
            continue;
        }
        if (last != kUnknownKey && rank <= last) return rd.fail("\"" + key + "\" is out of order or listed twice");
        last = rank;
    }
    return true;
}

void read_bool(Reader& rd, const Json& root, std::string_view key, bool& out) {
    if (const Json* v = rd.field(root, key, Json::Kind::Bool, "")) out = v->boolean;
}

// Invalid UTF-8 becomes U+FFFD. Map file names are ASCII by the writer; this only keeps the pick total.
std::wstring utf16_of(std::string_view s) {
    std::wstring out;
    out.reserve(s.size());
    std::size_t i = 0;
    while (i < s.size()) {
        const unsigned char lead = static_cast<unsigned char>(s[i]);
        int           extra = -1;
        std::uint32_t cp = 0;
        if (lead < 0x80) extra = 0, cp = lead;
        else if ((lead & 0xE0) == 0xC0) extra = 1, cp = lead & 0x1Fu;
        else if ((lead & 0xF0) == 0xE0) extra = 2, cp = lead & 0x0Fu;
        else if ((lead & 0xF8) == 0xF0) extra = 3, cp = lead & 0x07u;
        bool ok = extra >= 0 && i + static_cast<std::size_t>(extra) < s.size();
        for (int k = 1; ok && k <= extra; ++k) {
            const unsigned char next = static_cast<unsigned char>(s[i + static_cast<std::size_t>(k)]);
            ok = (next & 0xC0) == 0x80;
            cp = (cp << 6) | (next & 0x3Fu);
        }
        if (!ok || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) {
            out += static_cast<wchar_t>(0xFFFD);
            ++i;
            continue;
        }
        i += static_cast<std::size_t>(extra) + 1;
        if (cp >= 0x10000) {
            cp -= 0x10000;
            out += static_cast<wchar_t>(0xD800 + (cp >> 10));
            out += static_cast<wchar_t>(0xDC00 + (cp & 0x3FF));
        } else {
            out += static_cast<wchar_t>(cp);
        }
    }
    return out;
}

// The optional "submode". Unlike engine_limits a bad value refuses the map: only a hand edit writes one,
// and a map that silently lost its sub-mode would play the wrong rules.
bool read_submode(const Json& root, MapManifest& out, std::string& error) {
    const Json* v = root.get("submode");
    if (v == nullptr) return true;
    if (v->kind == Json::Kind::String && kfclvl::is_submode(v->text)) {
        out.submode = v->text;
        return true;
    }
    error = "\"submode\" must be \"payload\" or \"capture_point\"";
    return false;
}

void read_engine_limits(const Json& root, MapManifest& out) {
    const Json* limits = root.get("engine_limits");
    if (limits == nullptr || limits->kind == Json::Kind::Null) return;
    if (limits->kind != Json::Kind::Object) {
        out.engine_limits_notes.push_back("\"engine_limits\" is not an object");
        return;
    }
    const std::pair<std::string_view, std::uint64_t*> keys[]{
        {"thread_scratch_mb", &out.engine_limits.thread_scratch_mb},
        {"physics_zone_stack_mb", &out.engine_limits.physics_zone_stack_mb},
        {"stack_max_allocs", &out.engine_limits.stack_max_allocs}};
    for (const auto& [key, value] : limits->fields) {
        std::uint64_t* slot = nullptr;
        for (const auto& [name, target] : keys) {
            if (key == name) slot = target;
        }
        if (slot == nullptr) {
            out.engine_limits_notes.push_back("unknown key \"" + key + "\"");
            continue;
        }
        std::uint64_t n = 0;
        const char*   end = value.text.data() + value.text.size();
        if (value.kind != Json::Kind::Number || std::from_chars(value.text.data(), end, n).ptr != end ||
            n > 0xFFFFFFFFull) {
            out.engine_limits_notes.push_back("\"" + key + "\" is not an integer 0..4294967295");
            continue;
        }
        *slot = n;
    }
}

}  // namespace

const MemberInfo* MapManifest::member(std::string_view path) const noexcept {
    for (const MemberInfo& m : members) {
        if (m.path == path) return &m;
    }
    return nullptr;
}

bool parse_hash16(std::string_view text, std::uint64_t& out) noexcept {
    if (text.size() == 18 && text[0] == '0' && (text[1] == 'x' || text[1] == 'X')) text.remove_prefix(2);
    if (text.size() != 16) return false;
    std::uint64_t v = 0;
    for (char c : text) {
        v <<= 4;
        if (c >= '0' && c <= '9') v |= static_cast<std::uint64_t>(c - '0');
        else if (c >= 'a' && c <= 'f') v |= static_cast<std::uint64_t>(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') v |= static_cast<std::uint64_t>(c - 'A' + 10);
        else return false;
    }
    out = v;
    return true;
}

std::string hash16(std::uint64_t value) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out(16, '0');
    for (int i = 0; i < 16; ++i) out[i] = kHex[(value >> (60 - 4 * i)) & 0xF];
    return out;
}

std::string program_member(std::uint64_t asset) { return std::string(kfclvl::kOverlayScriptsDir) + hash16(asset) + ".ecsp"; }

std::optional<std::string> wrong_format_refusal(std::string_view file_name, std::string_view json) {
    const std::optional<std::uint64_t> format = kfclvl::format2::manifest_format(json);
    if (!format || *format == kfclvl::format2::kFormatVersion) return std::nullopt;
    return kfclvl::format2::wrong_format_sentence(file_name, *format);
}

void accept_any_platform_for_test(bool on) noexcept { g_accept_any_platform = on; }

bool parse_map_manifest(std::string_view json, MapManifest& out, std::string& error) {
    error.clear();
    out = MapManifest{};
    Json root;
    if (!JsonParser(json).parse(root) || root.kind != Json::Kind::Object) {
        error = "manifest.json is not valid JSON";
        return false;
    }
    Reader rd(error);

    const std::uint64_t format = rd.number(root, "format", "");
    if (rd.ok() && format != kfclvl::format2::kFormatVersion) {
        return rd.fail("format " + std::to_string(format) + " is not the format this loader reads (" +
                       std::to_string(kfclvl::format2::kFormatVersion) + ")");
    }
    if (rd.ok() && !read_key_order(rd, root, out)) return false;
    // Shipped loaders refuse x.quest.kfclvl on its name; this catches a renamed one (QUEST follow-up 3.4.5).
    if (const Json* platform = root.get(kfclvl::kPlatformKey);
        rd.ok() && platform != nullptr && !(platform->kind == Json::Kind::String && platform->text == "win10") && !g_accept_any_platform) {
        return rd.fail("this is a Quest map file; it does not load on PC");
    }
    for (std::size_t k = 0; k < kfclvl::format2::kRequiredManifestKeys && rd.ok(); ++k) {
        const std::string_view key = kfclvl::format2::kManifestKeys[k];
        if (root.get(key) == nullptr) rd.fail("\"" + std::string(key) + "\" is missing");
    }
    out.name = rd.text(root, "name", "");
    out.level_hash = rd.hash(root, "level_hash", "");
    out.parent = rd.text(root, "parent", "");
    out.parent_hash = rd.hash(root, "parent_hash", "");
    out.author = rd.text(root, "author", "");
    out.version = rd.text(root, "version", "");
    const std::uint64_t loader_min = rd.number(root, "loader_min", "");
    const std::uint64_t loader_max = rd.number(root, "loader_max", "");
    read_bool(rd, root, "replaces_stock", out.replaces_stock);
    out.clone_source_hash = rd.hash(root, "clone_source_hash", "");
    if (!rd.ok()) return false;

    if (!kfclvl::is_valid_map_name(out.name)) return rd.fail("map name \"" + out.name + "\" is not valid");
    if (loader_min > kfclvl::format2::kLoaderApiVersion || loader_max < kfclvl::format2::kPlainMapLoaderApi) {
        return rd.fail("needs loader API " + std::to_string(loader_min) + ".." + std::to_string(loader_max) +
                       "; this loader is " + std::to_string(kfclvl::format2::kLoaderApiVersion));
    }
    out.loader_min = static_cast<std::uint32_t>(loader_min);
    out.loader_max = static_cast<std::uint32_t>(loader_max);

    if (const Json* g = rd.field(root, "gametypes", Json::Kind::Array, "")) {
        for (const Json& item : g->items) {
            if (item.kind == Json::Kind::String) out.gametypes.push_back(item.text);
        }
    }

    const Json* members = rd.field(root, "members", Json::Kind::Array, "");
    if (!rd.ok()) return false;
    for (const Json& m : members->items) {
        if (m.kind != Json::Kind::Object) return rd.fail("a \"members\" entry is not an object");
        MemberInfo info;
        info.path = rd.text(m, "path", "members: ");
        info.size = rd.number(m, "size", "members: ");
        info.sha256 = rd.sha(m, "members: ");
        if (!rd.ok()) return false;
        out.members.push_back(std::move(info));
    }

    if (!read_adds(rd, root, out, out.adds)) return false;
    if (!read_overrides(rd, root, *out.adds, out.override_entries)) return false;
    if (!read_config_redirects(rd, root, *out.adds, out.config_redirects)) return false;

    const Json* scripts = rd.field(root, "scripts", Json::Kind::Array, "");
    if (!rd.ok()) return false;
    if (scripts->items.size() > kMaxScripts) return rd.fail("\"scripts\" has more than " + std::to_string(kMaxScripts) + " entries");
    for (const Json& s : scripts->items) {
        ScriptInfo info;
        if (!read_script(rd, s, out, info)) return false;
        for (const ScriptInfo& other : out.scripts) {
            if (other.asset == info.asset) return rd.fail("script " + hash16(info.asset) + " is listed twice");
        }
        out.scripts.push_back(std::move(info));
    }
    if (rd.ok() && !read_submode(root, out, error)) return false;
    if (rd.ok()) read_engine_limits(root, out);
    return rd.ok();
}

std::vector<ShadowedMap> pick_one_per_level(std::span<const PickCandidate> candidates) {
    std::vector<std::wstring> wide;
    wide.reserve(candidates.size());
    for (const PickCandidate& c : candidates) wide.push_back(utf16_of(c.file_name));
    std::vector<std::size_t> order(candidates.size());
    for (std::size_t i = 0; i < order.size(); ++i) order[i] = i;
    std::sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) {
        if (candidates[a].level_hash != candidates[b].level_hash) {
            return candidates[a].level_hash < candidates[b].level_hash;
        }
        return kfclvl::format2::pick_precedes(wide[a], wide[b]);
    });
    std::vector<ShadowedMap> shadowed;
    std::size_t              winner = 0;
    for (std::size_t i = 1; i < order.size(); ++i) {
        if (candidates[order[i]].level_hash != candidates[order[winner]].level_hash) {
            winner = i;
        } else {
            shadowed.push_back({order[winner], order[i]});
        }
    }
    return shadowed;
}

std::string shadowed_line(std::string_view level_name, std::string_view winner_file, std::string_view loser_file) {
    std::string line = "loader.map.shadowed level=";
    line.append(level_name).append(" using ").append(winner_file).append(" over ").append(loser_file);
    return line;
}

}  // namespace echo::maploader
