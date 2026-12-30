// §3.4: LROOT\index.json, a full rescan of maps\*.kfclvl (never .testmap), deterministic so an unchanged folder
// rewrites identical bytes. The loader does not read it in 0.1.13; a later CDN downloader extends it.
#include "local_internal.hpp"

#include <echo/distribution/kfclvl_format.hpp>
#include <echo/distribution/play.hpp>
#include <echo/foundation/work_counters.hpp>

#include <yyjson.h>

#include <algorithm>
#include <cwctype>

namespace echo::nevr {

namespace fs = std::filesystem;
using namespace detail;

namespace {

std::string json_string(std::string_view s) {
    std::string out = "\"";
    for (const char c : s) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (static_cast<unsigned char>(c) < 0x20) {
                    char escaped[8];
                    std::snprintf(escaped, sizeof escaped, "\\u%04x", static_cast<unsigned char>(c));
                    out += escaped;
                } else {
                    out += c;
                }
        }
    }
    return out + "\"";
}

struct ManifestFacts { std::string name, version, level_hash; };

std::optional<ManifestFacts> manifest_facts(const std::string& manifest) {
    yyjson_doc* doc = yyjson_read(manifest.data(), manifest.size(), 0);
    if (!doc) return std::nullopt;
    yyjson_val* root = yyjson_doc_get_root(doc);
    const auto text = [&](const char* key) {
        yyjson_val* v = yyjson_obj_get(root, key);
        return yyjson_is_str(v) ? std::string(yyjson_get_str(v), yyjson_get_len(v)) : std::string();
    };
    ManifestFacts facts{text("name"), text("version"), text("level_hash")};
    yyjson_doc_free(doc);
    return facts;
}

const char* source_name(MapSource s) {
    switch (s) {
        case MapSource::Export: return "export";
        case MapSource::Migrated: return "migrated";
        case MapSource::Dropped: return "dropped";
    }
    return "dropped";
}

}  // namespace

Status write_maps_index(const fs::path& lroot, const std::map<std::string, MapSource>& sources) {
    const fs::path maps_dir = lroot / L"maps";
    std::vector<std::pair<std::string, fs::path>> maps;   // file name (UTF-8) -> path
    std::error_code ec;
    for (fs::directory_iterator it(maps_dir, ec), end; !ec && it != end; it.increment(ec)) {
        if (!it->is_regular_file(ec)) continue;
        std::wstring ext = it->path().extension().native();
        for (wchar_t& c : ext) c = static_cast<wchar_t>(std::towlower(c));
        const std::string file = path_utf8(it->path().filename());
        if (ext != L".kfclvl" || file.front() == '.') continue;
        // A Quest map file is neither listed nor an error row (follow-up 3.4.2); a renamed one is caught by its manifest below.
        if (kfclvl::is_quest_map_file_name(it->path().filename().native()) && !perf::mutant("maps-index-lists-quest")) continue;
        maps.emplace_back(file, it->path());
    }
    std::sort(maps.begin(), maps.end());

    std::string json = "{ \"schema\": 1,\n  \"maps\": [";
    std::size_t listed = 0;
    for (std::size_t i = 0; i < maps.size(); ++i) {
        const auto& [file, path] = maps[i];
        const std::string stem = path_utf8(path.stem());
        MapSource source = MapSource::Dropped;
        if (auto it = sources.find(file); it != sources.end()) source = it->second;
        else if (auto by_stem = sources.find(stem); by_stem != sources.end()) source = by_stem->second;

        std::string name = stem, version, level_hash, error;
        const Result<std::string> sha = sha256_file(path);
        if (!sha.has_value()) {
            error = first_message(sha);
        } else if (const Result<std::string> manifest = dist::read_map_manifest(path); !manifest.has_value()) {
            error = first_message(manifest);
        } else if (const std::optional<std::string> platform = kfclvl::manifest_platform(manifest.value());
                   platform && *platform != "win10" && !perf::mutant("maps-index-lists-quest")) {
            continue;
        } else if (const std::optional<ManifestFacts> facts = manifest_facts(manifest.value()); !facts) {
            error = "the map's manifest.json is not valid JSON";
        } else {
            if (!facts->name.empty()) name = facts->name;
            version = facts->version;
            level_hash = facts->level_hash;
        }
        json += listed++ == 0 ? "\n" : ",\n";
        json += "    { \"map_id\": " + json_string(std::string(nevr_layout::kLocalMapIdPrefix) + stem) + ", \"name\": " + json_string(name);
        if (error.empty()) json += ", \"version\": " + json_string(version) + ", \"level_hash\": " + json_string(level_hash);
        if (sha.has_value()) json += ", \"sha256\": " + json_string(sha.value());
        json += ", \"file\": " + json_string("maps/" + file) + ", \"source\": " + json_string(source_name(source));
        if (!error.empty()) json += ", \"error\": " + json_string(error);
        json += " }";
    }
    json += listed == 0 ? "] }\n" : "\n  ] }\n";

    const fs::path index = lroot / std::wstring(nevr_layout::kMapsIndexFile);
    if (const Result<std::string> current = read_text(index); current.has_value() && current.value() == json) return {};
    return write_file_atomic(index, json);
}

}  // namespace echo::nevr
