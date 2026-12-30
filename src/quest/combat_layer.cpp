#include <echo/quest/combat_layer.hpp>

#include <algorithm>
#include <cctype>
#include <charconv>
#include <memory>
#include <set>
#include <utility>

#include <echo/distribution/play.hpp>
#include <echo/foundation/app_data.hpp>
#include <echo/foundation/hex_key.hpp>
#include <echo/foundation/id_name.hpp>
#include <echo/foundation/stream_sinks.hpp>
#include <echo/platform/platform.hpp>
#include <echo/quest/platform_corpus.hpp>
#include <echo/quest/rules.hpp>
#include <yyjson.h>

namespace echo::quest {
namespace {

namespace fs = std::filesystem;
using platform::Platform;

constexpr std::string_view kManifests = "data/rad15/android/manifests/";
constexpr std::string_view kPackages = "data/rad15/android/packages/";
constexpr std::string_view kLevelType = "CGameLevelInfoResource";

struct FreeDoc {
    void operator()(yyjson_doc* d) const { yyjson_doc_free(d); }
};

Diagnostic fault(std::string code, std::string message) { return {Severity::Blocking, std::move(code), std::move(message), {}, std::nullopt}; }

bool is_hex(std::string_view s, std::size_t digits) {
    return s.size() == digits && s.find_first_not_of("0123456789abcdef") == std::string_view::npos;
}

std::string text_of(yyjson_val* v) { return yyjson_is_str(v) ? std::string(yyjson_get_str(v), yyjson_get_len(v)) : std::string(); }
std::string lower_text_of(yyjson_val* v) {
    std::string text = text_of(v);
    std::ranges::transform(text, text.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return text;
}

bool is_part_name(std::string_view name) {
    if (name.size() < 18 || name.size() > 21 || !is_hex(name.substr(0, 16), 16) || name[16] != '_') return false;
    const std::string_view number = name.substr(17);
    return number.find_first_not_of("0123456789") == std::string_view::npos && (number.size() == 1 || number[0] != '0');
}

// Letters, digits, '.', '_' and '-' between single slashes. The names go into commands for the headset and into paths here.
bool is_side_file(std::string_view member) {
    if (!member.starts_with("lib/arm64-v8a/") && !member.starts_with("afk/")) return false;
    const bool plain = std::ranges::all_of(member, [](unsigned char c) { return c < 0x80 && (std::isalnum(c) || c == '.' || c == '_' || c == '-' || c == '/'); });
    return plain && !member.ends_with('/') && member.find("//") == std::string_view::npos && member.find("/.") == std::string_view::npos;
}

std::string name_or_number(u64 id) {
    return foundation::deployed_game_name(id).value_or("no known name, " + foundation::key_spelling(foundation::HexKey(id)));
}

std::string type_text(u64 android) {
    for (const auto& [swaps, note] : {std::pair{platform::type_swaps(), ""}, std::pair{platform::sidecar_swaps(), " (GPU)"}})
        for (const platform::TypeSwap& swap : swaps)
            if (swap.android == android) return std::string(swap.name) + note;
    for (const FamilyType& type : quest_family_types())
        if (type.win10 == android) return std::string(type.name) + (type.sidecar ? " (GPU)" : "");
    return name_or_number(android);
}

}  // namespace

fs::path combat_layer_folder() { return app_data_root() / "quest-data" / "combat"; }

std::string combat_needed(std::string_view who) {
    return std::string(who) + " Echo Combat from EVR-Runtime. Turn it on, start the game once, then try again.";
}

bool is_combat_data(std::string_view member) {
    if (member.starts_with(kManifests)) return is_hex(member.substr(kManifests.size()), 16);
    return member.starts_with(kPackages) && is_part_name(member.substr(kPackages.size()));
}

Result<ContentPack> parse_combat_pack(std::string_view json) {
    const auto refuse = [](std::string why) { return Result<ContentPack>(std::vector{fault("QUEST.COMBAT.PACK_JSON", "The combat pack's pack.json: " + std::move(why))}); };
    const std::unique_ptr<yyjson_doc, FreeDoc> doc(yyjson_read(json.data(), json.size(), 0));
    yyjson_val* const                          root = doc ? yyjson_doc_get_root(doc.get()) : nullptr;
    if (yyjson_get_uint(yyjson_obj_get(root, "format")) != 1) return refuse("the format is not 1.");
    ContentPack pack;
    pack.id = text_of(yyjson_obj_get(root, "id"));
    pack.version = text_of(yyjson_obj_get(root, "version"));
    pack.order = static_cast<u32>(yyjson_get_uint(yyjson_obj_get(root, "order")));
    if (pack.id != "combat") return refuse("it is another pack.");

    std::size_t       i = 0, n = 0;
    yyjson_val *      key = nullptr, *value = nullptr;
    yyjson_val* const base = yyjson_obj_get(root, "base_manifest_sha256");
    yyjson_obj_foreach(base, i, n, key, value) pack.base_manifests.emplace(text_of(key), lower_text_of(value));
    bool              has_manifest = false;
    yyjson_val* const files = yyjson_obj_get(root, "files");
    yyjson_obj_foreach(files, i, n, key, value) {
        const std::string member = text_of(key), sha256 = lower_text_of(yyjson_obj_get(value, "sha256"));
        yyjson_val* const size = yyjson_obj_get(value, "size");
        if (!is_combat_data(member) && !is_side_file(member)) return refuse("it lists a file that doesn't belong in a pack.");
        if (!is_hex(sha256, 64) || !yyjson_is_uint(size)) return refuse(member + " has no sha256 or no size.");
        has_manifest = has_manifest || member.starts_with(kManifests);
        pack.files[member] = {sha256, yyjson_get_uint(size)};
    }
    if (!has_manifest) return refuse("it lists no game data.");
    return pack;
}

Result<CombatLayer> open_combat_layer(const fs::path& folder) {
    const std::vector<Diagnostic> none{fault("QUEST.COMBAT.NONE", combat_needed("This map needs"))};
    const Result<std::vector<u8>> json = fs_bytes::read_all_bytes(folder / kContentIndex);
    if (!json.has_value()) return none;
    const Result<ContentPack> pack = parse_combat_pack({reinterpret_cast<const char*>(json.value().data()), json.value().size()});
    if (!pack.has_value()) return none;

    CombatLayer layer{folder, pack.value().version, {}, {}, pack.value().base_manifests};
    for (const auto& [member, file] : pack.value().files) {
        if (const std::optional<u64> script = library_script(member)) layer.scripts.push_back(*script);
        if (!is_combat_data(member)) continue;
        std::error_code ec;
        const u64       size = fs::file_size(folder / path_from_utf8(member), ec);
        if (ec || size != file.size) return none;
    }
    std::ranges::sort(layer.scripts);
    const std::string sum = dist::digest_hex(dist::Digest::Sha256, json.value());
    for (std::size_t i = 0; i < layer.pack_json_sha.size(); ++i) std::from_chars(sum.data() + 2 * i, sum.data() + 2 * i + 2, layer.pack_json_sha[i], 16);
    return layer;
}

Result<std::string> combat_layer_contents(const CombatLayer& layer) {
    u64 level_type = 0;
    for (const platform::TypeSwap& swap : platform::type_swaps())
        if (swap.name == kLevelType) level_type = swap.android;

    std::vector<dist::ResourceIndexEntry> rows;
    std::error_code                       ec;
    for (const fs::directory_entry& entry : fs::directory_iterator(layer.folder / path_from_utf8(kManifests), ec)) {
        const Result<std::vector<u8>> bytes = fs_bytes::read_all_bytes(entry.path());
        if (!bytes.has_value()) return std::vector<Diagnostic>(bytes.diagnostics().begin(), bytes.diagnostics().end());
        const Result<ManifestFile> file = unwrap_manifest_file(bytes.value());
        if (!file.has_value()) return std::vector<Diagnostic>(file.diagnostics().begin(), file.diagnostics().end());
        const Result<dist::ManifestPayload> payload = dist::read_manifest_payload(file.value().payload, Platform::Android);
        if (!payload.has_value()) return std::vector<Diagnostic>(payload.diagnostics().begin(), payload.diagnostics().end());
        rows.insert(rows.end(), payload.value().manifest.resources.begin(), payload.value().manifest.resources.end());
    }

    std::set<u64> levels;
    for (const dist::ResourceIndexEntry& row : rows)
        if (row.type_hash == level_type) levels.insert(row.resource_hash);
    std::map<u64, std::set<std::string>> tables;   // by level
    std::map<std::string, std::size_t>   others;   // type -> rows that belong to no level
    for (const dist::ResourceIndexEntry& row : rows) {
        if (levels.contains(row.resource_hash)) tables[row.resource_hash].insert(type_text(row.type_hash));
        else ++others[type_text(row.type_hash)];
    }

    std::string out = "Echo Combat " + layer.version + ", copied from the headset\n\n" + std::to_string(levels.size()) + " levels\n";
    for (const auto& [level, names] : tables) {
        out += "\n" + name_or_number(level) + ", " + std::to_string(names.size()) + " tables\n";
        for (const std::string& name : names) out += "  " + name + "\n";
    }
    out += "\nOther data\n";
    for (const auto& [type, count] : others) out += "  " + type + ": " + std::to_string(count) + "\n";
    out += "\n" + std::to_string(layer.scripts.size()) + " scripts\n";
    for (const u64 script : layer.scripts) out += "  " + name_or_number(script) + "\n";
    return out;
}

}  // namespace echo::quest
