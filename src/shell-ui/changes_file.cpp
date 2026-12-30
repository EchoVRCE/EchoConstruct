#include <ui/changes_file.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <future>
#include <map>
#include <set>
#include <sstream>
#include <unordered_set>

#include <echo/distribution/stock_index.hpp>
#include <echo/foundation/outside_name.hpp>
#include <echo/foundation/primitives.hpp>
#include <echo/importers/model_import.hpp>
#include <echo/mcp/json.hpp>
#include <echo/persistence/blob_ref.hpp>
#include <echo/publish/publish.hpp>
#include <echo/spec-registry/registry.hpp>
#include <miniz.h>
#include <ui/author_fields.hpp>
#include <ui/blockout.hpp>
#include <ui/game_guard.hpp>
#include <ui/made_again.hpp>
#include <ui/map_templates.hpp>
#include <ui/new_map_finish.hpp>
#include <ui/picture_panel.hpp>
#include <ui/project_parts.hpp>
#include <ui/project_sidecars.hpp>
#include <ui/scripts_by_others.hpp>
#include <ui/share_zip.hpp>
#include <ui/user_templates.hpp>

#include "material_sidecar.hpp"

namespace echo::ui {
namespace fs = std::filesystem;
using fs_bytes::read_all_bytes;
using mcp::Json;
namespace {

using Bytes = std::vector<u8>;
using ByteView = std::span<const u8>;
using Members = std::map<std::string, Bytes, std::less<>>;   // by path inside the file

constexpr std::string_view kHead = "project.json";
constexpr std::string_view kList = "changes.bin";
constexpr std::string_view kImports = "imports.tsv";
constexpr std::string_view kPictures = "pictures.tsv";
constexpr std::string_view kSounds = "sounds.tsv";
constexpr std::string_view kLabels = "names.tsv";
constexpr std::string_view kMode = "mode.json";
constexpr std::string_view kInfo = "info.tsv";
constexpr std::string_view kPicture = "picture.png";
constexpr std::string_view kScene = "scene.tsv";
constexpr std::string_view kRulers = "rulers.tsv";
constexpr std::string_view kModelFolder = "models/";
constexpr std::string_view kPictureFolder = "pictures/";
constexpr std::string_view kSoundFolder = "sounds/";
constexpr std::string_view kMaterialFile = ".mtl";   // an .obj's, beside it
constexpr std::string_view kTemplatePrefix = "template:";

constexpr u64 kMaxFileBytes = 512ull << 20;
constexpr u64 kMaxMemberBytes = 256ull << 20;
constexpr u64 kMaxUnpackedBytes = 1ull << 30;
constexpr u64 kMaxTextBytes = 16ull << 20;
constexpr u32 kMaxMembers = 1024;

Diagnostic refusal(const char* code, std::string message) { return {Severity::Blocking, code, std::move(message), {}, {}}; }
Diagnostic note(const char* code, std::string message) { return {Severity::Info, code, std::move(message), {}, {}}; }

template <class T>
Result<T> refuse(const char* code, std::string message) {
    return Result<T>(std::vector<Diagnostic>{refusal(code, std::move(message))});
}
template <class T, class From>
Result<T> failed(const From& answer) {
    return Result<T>(std::vector<Diagnostic>(answer.diagnostics().begin(), answer.diagnostics().end()));
}
template <class T>
Result<T> damaged() {
    return refuse<T>("CHANGES.DAMAGED", "This file is damaged or isn't a map made with EchoConstruct, so it was not opened.");
}

Bytes bytes_of(std::string_view text) { return {text.begin(), text.end()}; }

std::string sha256_text(ByteView bytes) {
    const Result<model::Sha256> hash = persist::sha256(bytes);
    return hash.has_value() ? persist::sha256_hex(hash.value()) : std::string();
}

// A folder of its own, gone with this object.
class ScratchFolder {
public:
    explicit ScratchFolder(fs::path path) : path_(std::move(path)) {}
    ~ScratchFolder() {
        std::error_code ec;
        if (!path_.empty()) fs::remove_all(path_, ec);
    }
    ScratchFolder(const ScratchFolder&) = delete;
    ScratchFolder& operator=(const ScratchFolder&) = delete;
    const fs::path& path() const { return path_; }
    void            keep() { path_.clear(); }

private:
    fs::path path_;
};

std::string unique_name() {
    static std::atomic<u64> next{0};
    return std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + "-" + std::to_string(next++);
}

persist::FieldNames field_names() {
    const auto fields_of = [](u64 system) -> std::span<const registry::FieldSpec> {
        const registry::CrLayout* layout = registry::cr_layout_for_system(static_cast<CsNameHash>(system));
        if (layout == nullptr || layout->record == nullptr) return {};
        return {layout->record->fields.data(), layout->record->fields.size()};
    };
    return {[=](u64 system, u32 field) {
                for (const registry::FieldSpec& f : fields_of(system))
                    if (static_cast<u32>(f.id) == field) return std::string(f.name);
                return std::string();
            },
            [=](u64 system, std::string_view name) -> std::optional<u32> {
                for (const registry::FieldSpec& f : fields_of(system))
                    if (f.name == name) return static_cast<u32>(f.id);
                return std::nullopt;
            }};
}

// ── The game on this PC ─────────────────────────────────────────────────────────────────────────────

struct GameFile {
    std::string path;   // in the game's extracted files
    std::string sha256;
    bool        operator==(const GameFile&) const = default;
};

// Every file of the game the level ships, as the importer lists them.
std::vector<GameFile> game_files(const fs::path& corpus, const std::string& level) {
    char stem[24];
    std::snprintf(stem, sizeof stem, "0x%016llX", static_cast<unsigned long long>(rad_hash(level)));
    std::vector<GameFile> files;
    std::error_code       ec;
    for (fs::directory_iterator it(corpus, ec), end; !ec && it != end; it.increment(ec)) {
        for (const std::string& name : {level + ".bin", std::string(stem) + ".bin"}) {
            std::error_code missing;
            if (!fs::exists(it->path() / name, missing)) continue;
            const Result<Bytes> bytes = read_all_bytes(it->path() / name);
            files.push_back({path_utf8(it->path().filename()) + "/" + level, bytes.has_value() ? sha256_text(bytes.value()) : std::string()});
            break;
        }
    }
    std::ranges::sort(files, {}, &GameFile::path);
    return files;
}

// The game level a map's base is read from: the level itself, or its template's.
Result<std::string> base_level(const std::string& source, const fs::path& templates, std::string* template_sha) {
    if (!source.starts_with(kTemplatePrefix)) return source;
    const std::string key = source.substr(kTemplatePrefix.size());
    const fs::path    file = template_file(templates, key);
    const Result<Bytes>       bytes = read_all_bytes(file);
    const Result<MapTemplate> read = read_template(file);
    if (!bytes.has_value() || !read.has_value())
        return refuse<std::string>("CHANGES.NO_BASE", "The New map template this map started from is not in this version of EchoConstruct.");
    if (template_sha != nullptr) *template_sha = sha256_text(bytes.value());
    return read.value().source;
}

Status check_members(const Members& members, const publish::StockList& stock) {
    for (const auto& [name, bytes] : members) {
        if (!holds_game_bytes(bytes, stock)) continue;
        return Status({refusal("CHANGES.GAME_DATA", "This map can't be shared as changes: \"" + name + "\" holds data from the game's own files.")});
    }
    return {};
}

// ── What names this PC ──────────────────────────────────────────────────────────────────────────────

std::string environment(const wchar_t* name) {
    wchar_t*    value = nullptr;
    std::size_t length = 0;
    if (_wdupenv_s(&value, &length, name) != 0 || value == nullptr) return {};
    std::string text = path_utf8(fs::path(value));
    std::free(value);
    return text;
}

char lower(u8 c) { return static_cast<char>(c >= 'A' && c <= 'Z' ? c + 32 : c); }

// Whether the bytes hold a Windows user name of this PC or a full path, as UTF-8 or as UTF-16.
class PrivateText {
public:
    PrivateText() {
        for (std::string name : {environment(L"USERNAME"), path_utf8(path_from_utf8(environment(L"USERPROFILE")).filename())}) {
            std::ranges::transform(name, name.begin(), [](char c) { return lower(static_cast<u8>(c)); });
            if (name.size() >= 2 && std::ranges::find(names_, name) == names_.end()) names_.push_back(std::move(name));
        }
    }

    bool in(ByteView bytes) const {
        for (std::size_t stride : {1, 2})
            for (std::size_t at = 0; at + 4 * stride <= bytes.size(); ++at)
                if (path_at(bytes, at, stride) || name_at(bytes, at, stride)) return true;
        return false;
    }

    // Whether they name a folder of another computer: "\\nas\homes" or "//nas/homes". `text`: all of it is text; otherwise
    // the name must be eight letters long, or the bytes of a picture would look like one now and then.
    bool names_a_share(ByteView bytes, bool text) const {
        for (std::size_t stride : {1, 2})
            for (std::size_t at = 0; at + 6 * stride <= bytes.size(); ++at)
                if (share_at(bytes, at, stride, text)) return true;
        return false;
    }

private:
    static bool share_at(ByteView bytes, std::size_t at, std::size_t stride, bool text) {
        const auto slash = [](u8 c) { return c == '\\' || c == '/'; };
        const auto plain = [](u8 c) { return (lower(c) >= 'a' && lower(c) <= 'z') || (c >= '0' && c <= '9') || c == '.' || c == '-' || c == '_' || c == '$'; };
        const auto c = [&](std::size_t i) { return character(bytes, at, i, stride); };
        if (!slash(c(0)) || !slash(c(1))) return false;
        const u8 before = at >= stride ? bytes[at - stride] : 0;
        if (before == ':' || slash(before)) return false;   // "https://"
        std::size_t i = 2;
        while (i < 8 && slash(c(i))) ++i;   // "\\\\nas\\homes" in a JSON text
        const std::size_t name = i;
        while (plain(c(i))) ++i;
        if (i - name < 2 || !slash(c(i))) return false;
        while (slash(c(i))) ++i;
        if (!plain(c(i)) && !(text && c(i) >= 0x80)) return false;
        while (plain(c(i)) || slash(c(i))) ++i;
        return text || i - name >= 8;
    }

    // The character `i` places after `at`; 0 past the end or, in UTF-16, for anything but plain Latin.
    static u8 character(ByteView bytes, std::size_t at, std::size_t i, std::size_t stride) {
        const std::size_t where = at + i * stride;
        if (where + stride > bytes.size() || (stride == 2 && bytes[where + 1] != 0)) return 0;
        return bytes[where];
    }

    // "C:\..." or "C:/...". Eight more characters, or random bytes of a picture would look like one now and then.
    static bool path_at(ByteView bytes, std::size_t at, std::size_t stride) {
        if (bytes[at + stride] != ':') return false;
        const auto letter = [](u8 c) { return lower(c) >= 'a' && lower(c) <= 'z'; };
        const u8   slash = character(bytes, at, 2, stride);
        if (!letter(character(bytes, at, 0, stride)) || (slash != '\\' && slash != '/')) return false;
        if (at >= stride && letter(bytes[at - stride])) return false;   // "https://"
        for (std::size_t i = 3; i < 11; ++i) {
            const u8 c = character(bytes, at, i, stride);
            if (c < 0x20 || c == '"' || c == '<' || c == '>' || c == '|' || c == '?' || c == '*' || c == 0x7F) return false;
        }
        return true;
    }

    bool name_at(ByteView bytes, std::size_t at, std::size_t stride) const {
        for (const std::string& name : names_) {
            if (lower(bytes[at]) != name.front()) continue;
            std::size_t same = 1;
            while (same < name.size() && lower(character(bytes, at, same, stride)) == name[same]) ++same;
            if (same < name.size()) continue;
            // A short name also turns up by chance: it counts as part of a path only.
            const u8 before = at >= stride ? bytes[at - stride] : 0;
            if (name.size() >= 5 || before == '\\' || before == '/') return true;
        }
        return false;
    }

    std::vector<std::string> names_;   // lower case
};

// ── The zip ─────────────────────────────────────────────────────────────────────────────────────────

Result<Bytes> pack(const Members& members) {
    mz_zip_archive zip{};
    bool           ok = mz_zip_writer_init_heap(&zip, 0, 0) != 0;
    for (const auto& [name, bytes] : members) ok = ok && mz_zip_writer_add_mem(&zip, name.c_str(), bytes.data(), bytes.size(), MZ_DEFAULT_LEVEL);
    void*       archive = nullptr;
    std::size_t size = 0;
    ok = ok && mz_zip_writer_finalize_heap_archive(&zip, &archive, &size);
    mz_zip_writer_end(&zip);
    Bytes out;
    if (ok) out.assign(static_cast<const u8*>(archive), static_cast<const u8*>(archive) + size);
    mz_free(archive);
    return ok ? Result<Bytes>(std::move(out)) : refuse<Bytes>("CHANGES.WRITE", "The file could not be put together.");
}

// The name a member may have, and nothing else: the fixed ones, or a file in one of the three folders.
bool is_member_name(std::string_view name) {
    for (const std::string_view fixed : {kHead, kList, kImports, kPictures, kSounds, kLabels, kMode, kInfo, kPicture, kScene, kRulers})
        if (name == fixed) return true;
    if (name.size() > 200 || !is_plain_relative_path(name)) return false;
    const fs::path file = path_from_utf8(std::string(name));
    if (name.starts_with(kModelFolder)) return importers::is_model_file(file) || name.ends_with(kMaterialFile) || is_picture_file(file);
    if (name.starts_with(kPictureFolder)) return is_picture_file(file);
    return name.starts_with(kSoundFolder) && name.ends_with(".wav");
}

Result<Members> unpack(ByteView file) {
    const auto too_big = [] { return refuse<Members>("CHANGES.TOO_BIG", "This file holds more than a map can, so it was not opened."); };
    struct Reader {
        mz_zip_archive zip{};
        bool           open{};
        ~Reader() {
            if (open) mz_zip_reader_end(&zip);
        }
    } reader;
    reader.open = !file.empty() && mz_zip_reader_init_mem(&reader.zip, file.data(), file.size(), 0);
    if (!reader.open) return damaged<Members>();
    const mz_uint count = mz_zip_reader_get_num_files(&reader.zip);
    if (count > kMaxMembers) return too_big();

    // Every name and size is checked before anything is unpacked. How far a member unpacks says nothing here: a picture
    // of one colour packs a thousand to one.
    std::map<std::string, std::size_t> sizes;
    std::unordered_set<std::string>    on_disk;   // Windows sees "Door" and "door" as one file
    u64                                total = 0;
    for (mz_uint i = 0; i < count; ++i) {
        mz_zip_archive_file_stat stat{};
        if (!mz_zip_reader_file_stat(&reader.zip, i, &stat)) return damaged<Members>();
        const std::string name = stat.m_filename;
        std::string       lowered = name;
        std::ranges::transform(lowered, lowered.begin(), [](char c) { return lower(static_cast<u8>(c)); });
        if (!is_member_name(name) || !on_disk.insert(lowered).second)
            return refuse<Members>("CHANGES.UNSAFE", "This file holds something a map can't hold, so it was not opened.");
        if (stat.m_is_directory || stat.m_is_encrypted || !stat.m_is_supported) return damaged<Members>();
        const bool text = name.find('/') == std::string::npos && name != kList;
        if (stat.m_uncomp_size > (text ? kMaxTextBytes : kMaxMemberBytes)) return too_big();
        total += stat.m_uncomp_size;
        if (total > kMaxUnpackedBytes) return too_big();
        sizes.emplace(name, static_cast<std::size_t>(stat.m_uncomp_size));
    }
    Members members;
    for (mz_uint i = 0; i < count; ++i) {
        mz_zip_archive_file_stat stat{};
        if (!mz_zip_reader_file_stat(&reader.zip, i, &stat)) return damaged<Members>();
        Bytes& bytes = members[stat.m_filename];
        bytes.resize(sizes[stat.m_filename]);
        if (!bytes.empty() && !mz_zip_reader_extract_to_mem(&reader.zip, i, bytes.data(), bytes.size(), 0)) return damaged<Members>();
    }
    return Result<Members>(std::move(members));
}

// ── Head ────────────────────────────────────────────────────────────────────────────────────────────

struct Head {
    std::string              name;       // the map's
    std::string              source;     // MapComparison::source
    std::string              base_name;
    std::string              template_sha256;
    std::vector<std::string> levels;     // the other levels its kits are from
    std::vector<GameFile>    files;      // of the base's level and of `levels`
    bakes::FinalQualitySetting quality;
    bool                     launch_arguments{};   // the map has its own, which stay with the sender
    std::string              content;   // content_hash of the finished map, parts made again included
};

std::string hash_text(u64 hash) {
    char text[17];
    std::snprintf(text, sizeof text, "%016llx", static_cast<unsigned long long>(hash));
    return text;
}

std::string write_head(const Head& head) {
    Json root = Json::object();
    root.set("format", Json(static_cast<double>(kChangesFileFormat)));
    root.set("name", Json(head.name));
    root.set("source", Json(head.source));
    root.set("base_name", Json(head.base_name));
    root.set("template_sha256", Json(head.template_sha256));
    Json levels = Json::array();
    for (const std::string& level : head.levels) levels.push(Json(level));
    root.set("levels", std::move(levels));
    Json files = Json::array();
    for (const GameFile& f : head.files) {
        Json row = Json::object();
        row.set("path", Json(f.path));
        row.set("sha256", Json(f.sha256));
        files.push(std::move(row));
    }
    root.set("game_files", std::move(files));
    Json quality = Json::object();
    quality.set("level", Json(static_cast<double>(head.quality.level)));
    quality.set("texel_samples", Json(static_cast<double>(head.quality.texel_samples)));
    quality.set("bounces", Json(static_cast<double>(head.quality.bounces)));
    quality.set("filter_strength", Json(static_cast<double>(head.quality.filter_strength)));
    quality.set("new_chart_scale", Json(static_cast<double>(head.quality.new_chart_scale)));
    quality.set("volume_lights", Json(head.quality.volume_lights));
    root.set("quality", std::move(quality));
    root.set("launch_arguments", Json(head.launch_arguments));
    root.set("content", Json(head.content));
    return root.dump();
}

Result<Head> read_head(const Bytes& text) {
    std::string               error;
    const std::optional<Json> root = Json::parse(std::string_view(reinterpret_cast<const char*>(text.data()), text.size()), &error);
    if (!root || !root->is_object()) return damaged<Head>();
    const double format = (*root)["format"].as_number(0);
    if (format > kChangesFileFormat) return refuse<Head>("CHANGES.NEWER", "This map was made with a newer version of EchoConstruct. Update EchoConstruct to open it.");
    if (format != kChangesFileFormat) return damaged<Head>();
    Head head;
    head.name = (*root)["name"].as_string();
    head.source = (*root)["source"].as_string();
    head.base_name = (*root)["base_name"].as_string();
    head.template_sha256 = (*root)["template_sha256"].as_string();
    const Json& levels = (*root)["levels"];
    for (std::size_t i = 0; i < levels.size(); ++i) head.levels.push_back(levels[i].as_string());
    const Json& files = (*root)["game_files"];
    for (std::size_t i = 0; i < files.size(); ++i) head.files.push_back({files[i]["path"].as_string(), files[i]["sha256"].as_string()});
    const auto count = [&](const char* key) { return static_cast<u32>(std::clamp((*root)["quality"][key].as_number(0), 0.0, 1e6)); };
    head.quality.level = static_cast<bakes::FinalLevel>(std::min(count("level"), static_cast<u32>(bakes::FinalLevel::Custom)));
    head.quality.texel_samples = count("texel_samples");
    head.quality.bounces = count("bounces");
    head.quality.filter_strength = static_cast<f32>((*root)["quality"]["filter_strength"].as_number(1));
    head.quality.new_chart_scale = static_cast<f32>((*root)["quality"]["new_chart_scale"].as_number(1));
    head.quality.volume_lights = (*root)["quality"]["volume_lights"].as_bool(false);
    head.quality = bakes::clamped(head.quality);
    head.launch_arguments = (*root)["launch_arguments"].as_bool(false);
    head.content = (*root)["content"].as_string();

    // These names become parts of paths on this PC.
    const std::string base = head.source.starts_with(kTemplatePrefix) ? head.source.substr(kTemplatePrefix.size()) : head.source;
    const auto        is_game_level = [](const std::string& level) { return is_plain_file_name(level) && dist::stock_level_name(static_cast<u64>(rad_hash(level))).has_value(); };
    if (!is_plain_file_name(head.name) || !is_plain_file_name(base) || (!head.base_name.empty() && !is_plain_file_name(head.base_name))) return damaged<Head>();
    if (base == head.source && !is_game_level(base)) return damaged<Head>();
    if (head.levels.size() > 16 || !std::ranges::all_of(head.levels, is_game_level)) return damaged<Head>();
    if (std::set(head.levels.begin(), head.levels.end()).size() != head.levels.size()) return damaged<Head>();   // each is read, which takes seconds
    return Result<Head>(std::move(head));
}

// ── Files beside the project ────────────────────────────────────────────────────────────────────────

// Own files are recorded by the readers and writers a project uses, in a folder of their own.
Bytes text_of(const fs::path& file) {
    std::error_code ec;
    if (!fs::exists(file, ec)) return {};
    Result<Bytes> bytes = read_all_bytes(file);
    return bytes.has_value() ? std::move(bytes.value()) : Bytes{};
}

void add_text(Members& members, std::string_view name, const fs::path& file) {
    if (Bytes text = text_of(file); !text.empty()) members.emplace(name, std::move(text));
}

std::string member_name(const fs::path& file) {
    std::string name = path_utf8(file.filename());
    for (char& c : name)
        if (!std::isalnum(static_cast<unsigned char>(c)) && c != '.' && c != '-' && c != '_') c = '_';
    return name;
}

std::string lower_type(const fs::path& file) {
    std::string type = path_utf8(file.extension());
    std::ranges::transform(type, type.begin(), [](char c) { return lower(static_cast<u8>(c)); });
    return type;
}

class OwnFiles {
public:
    // `cleaned` gets the name of each file whose copy lost something its author wrote into it.
    OwnFiles(Members& members, std::vector<Diagnostic>& notes, std::set<std::string>& cleaned, const PrivateText& names, fs::path scratch)
        : members_(members), notes_(notes), cleaned_(cleaned), private_(names), scratch_(std::move(scratch)) {}

    // The path the record keeps. A file that can't come along keeps its name: the map holds its imported form. `stamp` of
    // the file as imported becomes that of the copy, which lacks the author fields.
    // "models/3/tree.glb": the number keeps two files of one name apart.
    fs::path take(std::string_view folder, const fs::path& file, SourceStamp& stamp) {
        const std::string inside = std::string(folder) + std::to_string(++count_) + "/";
        const std::string name = inside + member_name(file);
        beside_.clear();
        beside_.emplace(file, member_name(file));
        const std::string why = put(name, file);
        if (!why.empty()) {
            leave("\"" + path_utf8(file.filename()) + "\"", why);
            return path_from_utf8(name);
        }
        const std::optional<SourceStamp> now = stamp_source(file);
        const fs::path                   copy = scratch_ / "copy";
        if (!now || now->size != stamp.size || now->hash != stamp.hash) return path_from_utf8(name);
        const Bytes& bytes = members_.at(name);
        std::ofstream(copy, std::ios::binary | std::ios::trunc).write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
        if (const std::optional<SourceStamp> cleaned = stamp_source(copy)) stamp = {cleaned->size, 0, cleaned->hash};
        return path_from_utf8(name);
    }

private:
    void leave(const std::string& what, const std::string& why) {
        notes_.push_back(note("CHANGES.FILE_LEFT_OUT", what + " is not in the file: " + why + " What it looks like in the map is."));
    }

    // Why the file stays out; empty: it is in.
    std::string put(const std::string& name, const fs::path& file) {
        std::error_code ec;
        if (file.empty() || !fs::is_regular_file(file, ec)) return "it is no longer on this PC.";
        if (fs::file_size(file, ec) > kMaxMemberBytes || !is_member_name(name)) return "it is larger than 256 MB, or its name can't be used on every PC.";
        Result<Bytes> read = read_all_bytes(file);
        if (!read.has_value()) return "it can't be read.";
        Bytes&            bytes = read.value();
        const Bytes       original = bytes;
        const std::string type = lower_type(file);
        const bool        text_model = type == ".obj" || type == kMaterialFile;
        if (text_model) {
            const std::string text = clean_obj_text({reinterpret_cast<const char*>(bytes.data()), bytes.size()}, [&](std::string_view named) { return put_beside(name, file, named); });
            bytes.assign(text.begin(), text.end());
        } else if (!clear_author_fields(type, bytes)) {
            return "it can hold your name, notes or folders where EchoConstruct can't take them out.";
        }
        const std::string words = gltf_words(type, bytes);   // data written as text is full of slashes
        const bool        on_network = words.empty() ? private_.names_a_share(bytes, text_model) : private_.names_a_share(bytes_of(words), true);
        if (on_network || private_.in(bytes) || private_.in(bytes_of(words))) return "it names a folder or the Windows user of this PC.";
        if (bytes != original) cleaned_.insert(path_utf8(file.filename()));
        members_.emplace(name, std::move(bytes));
        return {};
    }

    // An .obj reads its .mtl, and that its pictures, by name. They go into the model's folder; answers with the name there.
    std::string put_beside(const std::string& reader, const fs::path& file, std::string_view named) {
        const fs::path reference(std::string{named});   // as the importer reads it
        const fs::path source = file.parent_path() / reference;
        if (const auto known = beside_.find(source); known != beside_.end()) return known->second;
        const std::string plain = member_name(reference);
        const auto        same = [](const std::string& a, const std::string& b) { return std::ranges::equal(a, b, [](char x, char y) { return lower(static_cast<u8>(x)) == lower(static_cast<u8>(y)); }); };
        std::string       name = plain;
        for (int n = 2; std::ranges::any_of(beside_, [&](const auto& held) { return same(held.second, name); }); ++n) name = std::to_string(n) + "-" + plain;
        beside_.emplace(source, name);
        const std::string why = is_local_reference(reference) ? put(reader.substr(0, reader.rfind('/') + 1) + name, source) : "it is on another computer.";
        if (!why.empty()) leave("\"" + path_utf8(reference.filename()) + "\", which \"" + path_utf8(file.filename()) + "\" reads,", why);
        return name;
    }

    Members&                        members_;
    std::vector<Diagnostic>&        notes_;
    std::set<std::string>&          cleaned_;
    const PrivateText&              private_;
    fs::path                        scratch_;
    std::size_t                     count_ = 0;
    std::map<fs::path, std::string> beside_;   // the files of the model being taken, by their name in its folder
};

// Records of files outside the map move with it: what the map no longer holds is history.
void add_sources(ChangesFileRequest& request, OwnFiles& own, const fs::path& scratch, Members& members) {
    std::unordered_set<u64> held;
    for (const model::Resource& r : request.comparison.map.doc.resources) held.insert(static_cast<u64>(r.name));
    std::erase_if(request.imports, [&](const ImportSource& s) { return !s.meshes.empty() && std::ranges::none_of(s.meshes, [&](u64 mesh) { return held.contains(mesh); }); });
    std::erase_if(request.pictures, [&](const TextureSource& s) { return !held.contains(s.texture); });
    // `not_chosen`: this PC keeps a list of the files the user chose, and these paths are none.
    for (ImportSource& s : request.imports) {
        s.origin.stamp.write_time = 0;
        if (s.origin.blockout) continue;
        s.origin.not_chosen = own.take(kModelFolder, s.origin.named_file(), s.origin.stamp);
        s.origin.file.clear();
    }
    for (TextureSource& s : request.pictures) {
        s.stamp.write_time = 0;
        s.not_chosen = own.take(kPictureFolder, s.named_file(), s.stamp);
        s.file.clear();
    }
    const fs::path project = scratch / "map";
    write_import_sources(project, request.imports);
    write_texture_sources(project, request.pictures);
    write_project_labels(project, request.labels);
    add_text(members, kImports, import_sources_path(project));
    add_text(members, kPictures, texture_sources_path(project));
    add_text(members, kLabels, project_labels_path(project));
}

// A licence can ask for a credit, and that goes with the names.
Diagnostic credits_note(const std::set<std::string>& cleaned) {
    std::string files;
    for (const std::string& file : cleaned) files += (files.empty() ? "\"" : ", \"") + file + "\"";
    return note("CHANGES.CREDITS", "Names, tools, comments and copyright lines inside these files are not sent along: " + files
                                       + ". If you use somebody else's work and its licence asks for a credit, write the credit in the map's description.");
}

Status add_sounds(CustomSoundSet& sounds, const fs::path& scratch, std::set<std::string>& cleaned, Members& members) {
    for (CustomSound& s : sounds.sounds) {
        const std::string name = std::string(kSoundFolder) + s.name + ".wav";
        Result<Bytes>     wav = read_all_bytes(sounds.wav_path(s));
        if (!wav.has_value() || !is_member_name(name) || wav.value().size() > kMaxMemberBytes)
            return Status({refusal("CHANGES.SOUNDS", "The sound \"" + s.name + "\" can't be read, so the map can't be written without losing it. Import it again.")});
        s.file = name;
        const Bytes original = wav.value();
        if (!clear_author_fields(".wav", wav.value())) return Status({refusal("CHANGES.SOUNDS", "The sound \"" + s.name + "\" is damaged, so the map can't be written without losing it. Import it again.")});
        if (wav.value() != original) cleaned.insert(s.name + ".wav");
        members.emplace(name, std::move(wav.value()));
    }
    write_custom_sounds(scratch / "map", sounds);
    add_text(members, kSounds, custom_sounds_path(scratch / "map"));
    return {};
}

void add_map_info(ChangesFileRequest& request, const PrivateText& names, Members& members, std::vector<Diagnostic>& notes) {
    PublishInfo& info = request.info;
    if (names.in(bytes_of(info.author))) {
        info.author.clear();
        notes.push_back(note("CHANGES.AUTHOR", "The map's author is not in the file: it is the Windows user name of this PC. Enter another name in Map info to send one."));
    }
    members.emplace(kInfo, bytes_of(serialize_publish_info(info)));
    if (!request.picture.empty() && clear_author_fields(".png", request.picture)) members.emplace(kPicture, std::move(request.picture));
    if (!request.scene.sets.empty() || std::ranges::any_of(request.scene.bookmarks, &CameraBookmark::set)) {
        std::ostringstream text;
        write_scene_data(text, request.scene);
        members.emplace(kScene, bytes_of(text.str()));
    }
    if (!request.rulers.rulers.empty()) members.emplace(kRulers, bytes_of(format_rulers(request.rulers)));
}

// Finished lighting is made again; launch arguments belong to this PC, and a stranger may not set them.
void leave_out_local(persist::MapContent& map, const persist::MapContent& base) {
    map.doc.kept_bakes = base.doc.kept_bakes;
    map.settings.play_launch_args = base.settings.play_launch_args;
}

// After an undo the map holds a block-out shape of an earlier size, and the file has no undo history: each record keeps
// the size the map has.
void keep_sizes_in_use(ImportSources& imports, const model::Document& doc) {
    for (ImportSource& s : imports) {
        const std::optional<BlockoutParams> now = blockout_params_now(doc, s);
        if (!now) continue;
        const auto made = std::ranges::find_if(s.blockout_revisions, [&](const auto& revision) { return revision.second == *now; });
        s.origin.blockout = now;
        s.geometry = made->first;
        s.blockout_revisions = {*made};
    }
}

// The block-out shapes among the list's models, made again from their recorded sizes.
Result<std::vector<model::MeshBody>> own_shapes(const ImportSources& imports, const persist::ChangeList& list) {
    std::unordered_set<u64> models;
    for (const persist::MapChange& c : list.changes)
        if (c.area == persist::ChangeArea::Resource && c.part == static_cast<u64>(model::ResourceKind::Mesh)) models.insert(c.object);
    using Shapes = std::vector<model::MeshBody>;
    constexpr std::size_t kMaxCorners = 500'000;   // some 20,000 boxes; the check keeps every byte of them in a table
    Shapes                shapes;
    std::size_t           corners = 0;
    for (const ImportSource& s : imports) {
        if (!s.origin.blockout || std::ranges::none_of(s.meshes, [&](u64 mesh) { return models.erase(mesh) != 0; })) continue;
        shapes.push_back(blockout_mesh(*s.origin.blockout));
        corners += shapes.back().positions.size();
        if (corners > kMaxCorners) return refuse<Shapes>("CHANGES.TOO_BIG", "This map has more block-out shapes than a small file can hold.");
    }
    return Result<Shapes>(std::move(shapes));
}

bool names_level_file(const persist::MapChange& c) { return c.area == persist::ChangeArea::Import && (c.op == persist::ChangeOp::Add || c.op == persist::ChangeOp::Change); }

Status write_whole(const fs::path& out, ByteView bytes) {
    fs::path staged = out;
    staged += ".part";
    std::error_code ec;
    {
        std::ofstream file(staged, std::ios::binary | std::ios::trunc);
        file.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
        file.flush();
        if (!file) ec = std::make_error_code(std::errc::io_error);
    }
    if (!ec) fs::rename(staged, out, ec);
    if (!ec) return {};
    std::error_code ignored;
    fs::remove(staged, ignored);
    return Status({refusal("CHANGES.WRITE", "The file could not be written to " + path_utf8(out) + ". The disk may be full, or the file open in another program.")});
}

Result<ChangesFileWritten> write_file(ChangesFileRequest& request, const fs::path& out, std::shared_ptr<const MapBase> kept) {
    using Written = ChangesFileWritten;
    MapComparison& now = request.comparison;
    std::string               template_sha;
    const Result<std::string> level = base_level(now.source, now.templates, &template_sha);
    if (!level.has_value()) return failed<Written>(level);
    std::future<Result<std::shared_ptr<const GameGuard>>> guarding = std::async(std::launch::async, [&] { return kept_game_guard(now.corpus, request.hash_cache); });
    std::future<std::vector<GameFile>>              hashing = std::async(std::launch::async, [&] { return game_files(now.corpus, level.value()); });

    Result<std::shared_ptr<const MapBase>> made = map_base_for(now, std::move(kept));
    if (!made.has_value()) return failed<Written>(made);
    kept = std::move(made.value());
    Head head;
    head.launch_arguments = now.map.settings.play_launch_args != kept->content.settings.play_launch_args;
    leave_out_local(now.map, kept->content);
    const Result<u64> whole = leave_out_made_parts(now.map, kept->content, now.corpus);
    if (!whole.has_value()) return failed<Written>(whole);
    head.content = hash_text(whole.value());
    Result<MapChanges> changes = changes_of_map(now, kept);
    if (!changes.has_value()) return failed<Written>(changes);
    const persist::ChangeList& list = changes.value().list;
    if (std::ranges::any_of(list.changes, names_level_file))
        return refuse<Written>("CHANGES.LEVEL_FILES", "This map ships level files of its own, and those can't be shared as changes.");
    keep_sizes_in_use(request.imports, now.map.doc);
    const Result<std::vector<model::MeshBody>> shapes = own_shapes(request.imports, list);
    if (!shapes.has_value()) return failed<Written>(shapes);
    if (const Status origin = persist::check_origin(kept->content, list, changes.value().others, shapes.value()); !origin.ok()) return failed<Written>(origin);
    // Built here first, as the other side will: a file that doesn't give this map is not written.
    Result<persist::MapContent> rebuilt = persist::apply_changes(kept->content, list, changes.value().others);
    if (!rebuilt.has_value()) return failed<Written>(rebuilt);
    if (const Status again = make_left_out_parts(rebuilt.value(), kept->content, now.corpus); !again.ok()) return failed<Written>(again);
    if (const Result<u64> content = persist::content_hash(rebuilt.value()); !content.has_value() || content.value() != whole.value())
        return refuse<Written>("CHANGES.RESULT", "The detail levels, cuts or tinted pictures of this map don't come back the same when they are made again, so the map was not written.");

    Written           written;
    Members           members;
    const PrivateText names;
    written.base = kept;
    written.notes = std::move(request.notes);
    std::error_code     ec;
    const ScratchFolder scratch(fs::temp_directory_path(ec) / ("EchoConstruct-changes-" + unique_name()));
    if (ec || !fs::create_directories(scratch.path(), ec)) return refuse<Written>("CHANGES.WRITE", "The temporary folder of this PC can't be written to.");
    if (head.launch_arguments) written.notes.push_back(note("CHANGES.LAUNCH", "The map's own launch arguments stay on this PC. Whoever opens the file starts the game with their own."));
    std::set<std::string> cleaned;
    OwnFiles              own(members, written.notes, cleaned, names, scratch.path());
    add_sources(request, own, scratch.path(), members);
    if (const Status sounds = add_sounds(request.sounds, scratch.path(), cleaned, members); !sounds.ok()) return failed<Written>(sounds);
    if (!cleaned.empty()) written.notes.push_back(credits_note(cleaned));
    write_mode_sidecar(scratch.path() / "map", request.mode);
    add_text(members, kMode, session_sidecar_path(scratch.path() / "map", ".mode"));
    add_map_info(request, names, members, written.notes);

    head.name = now.map.settings.level_name;
    head.source = now.source;
    head.base_name = now.base_name;
    head.template_sha256 = template_sha;
    head.files = hashing.get();
    head.quality = request.quality;
    for (const persist::OtherLevel& other : changes.value().others) {
        head.levels.push_back(other.name);
        const std::vector<GameFile> files = game_files(now.corpus, other.name);
        head.files.insert(head.files.end(), files.begin(), files.end());
    }
    const std::string text = write_head(head);
    members.emplace(kHead, Bytes(text.begin(), text.end()));
    members.emplace(kList, persist::write_change_list(list, field_names()));

    for (const auto& [name, bytes] : members) {
        const bool own_file = name.find('/') != std::string::npos;   // the network names in it were looked for when it was taken
        if (!names.in(bytes) && !names.in(bytes_of(name)) && (own_file || !names.names_a_share(bytes, false))) continue;
        return refuse<Written>("CHANGES.PRIVATE", "The map was not written: \"" + name + "\" would hold a folder or the Windows user name of this PC. "
                                                  "Look for it in Map info, in the names of the map, its objects and its files, and in the scripts' texts.");
    }
    const Result<std::shared_ptr<const GameGuard>> guard = guarding.get();
    if (!guard.has_value()) return failed<Written>(guard);
    if (const Status own_work = check_members(members, *guard.value()->stock); !own_work.ok()) return failed<Written>(own_work);

    const Result<Bytes> file = pack(members);
    if (!file.has_value()) return failed<Written>(file);
    if (file.value().size() > kMaxFileBytes || members.size() > kMaxMembers) return refuse<Written>("CHANGES.TOO_BIG", "The map's own files are too large to put in one file.");
    if (const Status saved = write_whole(out, file.value()); !saved.ok()) return failed<Written>(saved);
    written.bytes = file.value().size();
    for (const auto& [name, bytes] : members) written.members.push_back(name);
    return Result<Written>(std::move(written));
}

// ── Open ────────────────────────────────────────────────────────────────────────────────────────────

const Bytes* member(const Members& members, std::string_view name) {
    const auto found = members.find(name);
    return found == members.end() ? nullptr : &found->second;
}

Status put_file(const fs::path& file, ByteView bytes) {
    std::error_code ec;
    fs::create_directories(file.parent_path(), ec);
    std::ofstream out(file, std::ios::binary | std::ios::trunc);
    out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    out.flush();
    return out ? Status{} : Status({refusal("CHANGES.WRITE", "The map could not be written to " + path_utf8(file.parent_path()) + ". The disk may be full.")});
}

// The record of the imported models, which its reader takes from a folder.
Result<ImportSources> imports_in(const Members& members) {
    const Bytes* text = member(members, kImports);
    if (text == nullptr) return Result<ImportSources>(ImportSources{});
    std::error_code     ec;
    const ScratchFolder scratch(fs::temp_directory_path(ec) / ("EchoConstruct-changes-" + unique_name()));
    if (ec) return refuse<ImportSources>("CHANGES.WRITE", "The temporary folder of this PC can't be written to.");
    const fs::path raw = scratch.path() / "raw";
    if (const Status put = put_file(import_sources_path(raw), *text); !put.ok()) return failed<ImportSources>(put);
    return Result<ImportSources>(read_import_sources(raw));
}

// Read and written again like the records below, so only what the editor knows reaches the project.
Status put_map_info(const Members& members, const fs::path& folder, const fs::path& project) {
    const auto text = [&](std::string_view name) {
        const Bytes* bytes = member(members, name);
        return bytes == nullptr ? std::string_view() : std::string_view(reinterpret_cast<const char*>(bytes->data()), bytes->size());
    };
    if (member(members, kInfo) != nullptr)
        if (const Status written = write_publish_info(project, parse_publish_info(text(kInfo))); !written.ok()) return written;
    if (const Bytes* picture = member(members, kPicture)) {
        const fs::path raw = folder / "raw.png";
        if (const Status put = put_file(raw, *picture); !put.ok()) return put;
        const Status    taken = set_thumbnail_from_file(project, raw);
        std::error_code ec;
        fs::remove(raw, ec);
        if (!taken.ok()) return taken;
    }
    if (member(members, kScene) != nullptr) {
        std::ostringstream scene;
        write_scene_data(scene, parse_scene_data(text(kScene)));
        if (const Status put = put_file(scene_data_path(project), bytes_of(scene.str())); !put.ok()) return put;
    }
    if (RulerSet rulers; member(members, kRulers) != nullptr && parse_rulers(text(kRulers), rulers) == RulersRead::Ok)
        if (const Status put = put_file(rulers_path(project), bytes_of(format_rulers(rulers))); !put.ok()) return put;
    return {};
}

// The records name their files by where they are in the new project's folder.
Status put_own_files(const Members& members, const fs::path& folder, const fs::path& project) {
    const auto unsafe = [] { return Status({refusal("CHANGES.UNSAFE", "This file names files outside of the map, so it was not opened.")}); };
    for (const auto& [name, bytes] : members)
        if (name.find('/') != std::string::npos)
            if (const Status put = put_file(folder / path_from_utf8(name), bytes); !put.ok()) return put;

    const fs::path raw = folder / "raw";   // the sender's records, read here and written again
    const auto     raw_text = [&](std::string_view name, const fs::path& file) {
        const Bytes* text = member(members, name);
        return text != nullptr && put_file(file, *text).ok();
    };
    const auto place = [&](const fs::path& named, std::string_view inside, SourceStamp& stamp, fs::path& file) {
        const std::string name = path_utf8(named);
        if (!name.starts_with(inside) || !is_member_name(name)) return false;
        if (const std::optional<SourceStamp> now = peek_source(folder / named)) stamp.write_time = now->write_time;
        file = folder / named;
        return true;
    };
    if (raw_text(kImports, import_sources_path(raw))) {
        ImportSources imports = read_import_sources(raw);
        for (ImportSource& s : imports) {
            if (s.origin.blockout) continue;
            if (!importers::is_model_file(s.origin.named_file()) || !place(s.origin.named_file(), kModelFolder, s.origin.stamp, s.origin.not_chosen)) return unsafe();
            s.origin.file.clear();
        }
        write_import_sources(project, imports);
    }
    if (raw_text(kPictures, texture_sources_path(raw))) {
        TextureSources pictures = read_texture_sources(raw);
        for (TextureSource& s : pictures) {
            if (!place(s.named_file(), kPictureFolder, s.stamp, s.not_chosen)) return unsafe();
            s.file.clear();
        }
        write_texture_sources(project, pictures);
    }
    if (raw_text(kSounds, custom_sounds_path(raw))) {
        const CustomSoundSet sounds = read_custom_sounds(raw);
        for (const CustomSound& s : sounds.sounds)
            if (!s.file.starts_with(kSoundFolder) || !is_member_name(s.file)) return unsafe();
        write_custom_sounds(project, sounds);
    }
    if (raw_text(kLabels, project_labels_path(raw))) write_project_labels(project, read_project_labels(raw));
    if (const Status info = put_map_info(members, folder, project); !info.ok()) return info;
    std::error_code ec;
    for (const fs::path& file : {import_sources_path(raw), texture_sources_path(raw), custom_sounds_path(raw), project_labels_path(raw)}) fs::remove(file, ec);
    return {};
}

Result<ChangesFileOpened> open_file(const fs::path& file, const fs::path& folder, const LocalGame& here) {
    using Opened = ChangesFileOpened;
    const auto stopped = [&here] { return here.cancel && here.cancel->cancelled(); };
    const auto cancelled = [] { return refuse<Opened>("CHANGES.CANCELLED", "Opening was cancelled."); };
    std::error_code ec;
    if (path_is_taken(folder)) return refuse<Opened>("CHANGES.EXISTS", "There is already something at " + path_utf8(folder) + ". Pick a new folder for the map.");
    const u64 size = fs::file_size(file, ec);
    if (ec) return refuse<Opened>("CHANGES.READ", "The file " + path_utf8(file) + " can't be read.");
    if (size > kMaxFileBytes) return refuse<Opened>("CHANGES.TOO_BIG", "This file holds more than a map can, so it was not opened.");
    const Result<Bytes> bytes = read_all_bytes(file);
    if (!bytes.has_value()) return failed<Opened>(bytes);
    const Result<Members> unpacked = unpack(bytes.value());
    if (!unpacked.has_value()) return failed<Opened>(unpacked);
    const Members& members = unpacked.value();
    if (member(members, kHead) == nullptr || member(members, kList) == nullptr) return damaged<Opened>();
    const Result<Head> read = read_head(*member(members, kHead));
    if (!read.has_value()) return failed<Opened>(read);
    const Head& head = read.value();

    std::string               template_sha;
    const Result<std::string> level = base_level(head.source, here.templates, &template_sha);
    if (!level.has_value()) return failed<Opened>(level);
    std::vector<GameFile> files = game_files(here.corpus, level.value());
    for (const std::string& other : head.levels) {
        const std::vector<GameFile> more = game_files(here.corpus, other);
        files.insert(files.end(), more.begin(), more.end());
    }
    if (files.empty() || files != head.files)
        return refuse<Opened>("CHANGES.OTHER_GAME", "This map was made with another version of Echo VR than the one on this PC, so it can't be built here.");
    if (template_sha != head.template_sha256)
        return refuse<Opened>("CHANGES.OTHER_EDITOR", "This map was made with another version of EchoConstruct, whose New map template differs. Both of you need the same version.");

    if (stopped()) return cancelled();
    std::future<Result<std::shared_ptr<const GameGuard>>> guarding = std::async(std::launch::async, [&here] { return kept_game_guard(here.corpus, here.hash_cache); });
    MapComparison request;
    request.source = head.source;
    request.base_name = head.base_name;
    request.corpus = here.corpus;
    request.templates = here.templates;
    request.names = here.names;
    request.ops = here.ops;
    const Result<std::shared_ptr<const MapBase>> made = make_map_base(request);
    if (!made.has_value()) return failed<Opened>(made);
    const MapBase&                                 base = *made.value();
    const Result<std::vector<persist::OtherLevel>> others = open_other_levels(request, head.levels);
    if (!others.has_value()) return failed<Opened>(others);
    if (stopped()) return cancelled();

    const Result<persist::ChangeList> list = persist::read_change_list(*member(members, kList), field_names());
    if (!list.has_value()) return failed<Opened>(list);
    if (std::ranges::any_of(list.value().changes, names_level_file)) return refuse<Opened>("CHANGES.UNSAFE", "This file names files outside of the map, so it was not opened.");
    const Result<ImportSources> imports = imports_in(members);
    if (!imports.has_value()) return failed<Opened>(imports);
    const Result<std::vector<model::MeshBody>> shapes = own_shapes(imports.value(), list.value());
    if (!shapes.has_value()) return failed<Opened>(shapes);
    if (const Status origin = persist::check_origin(base.content, list.value(), others.value(), shapes.value()); !origin.ok()) return failed<Opened>(origin);
    const Result<std::shared_ptr<const GameGuard>> guard = guarding.get();
    if (!guard.has_value()) return failed<Opened>(guard);
    if (const Status own_work = check_members(members, *guard.value()->stock); !own_work.ok()) return failed<Opened>(own_work);
    if (stopped()) return cancelled();
    Result<persist::MapContent> applied = persist::apply_changes(base.content, list.value(), others.value());
    if (!applied.has_value()) return failed<Opened>(applied);
    persist::MapContent& map = applied.value();
    if (map.settings.level_name != head.name) return damaged<Opened>();   // the reader of the list checked the other names
    if (map.settings.play_launch_args != base.content.settings.play_launch_args)
        return refuse<Opened>("CHANGES.UNSAFE", "This map wants to start your game with its own settings, so it was not opened.");
    if (const Status again = make_left_out_parts(map, base.content, here.corpus, stopped); !again.ok()) return failed<Opened>(again);
    if (const Result<u64> content = persist::content_hash(map); !content.has_value() || hash_text(content.value()) != head.content)
        return refuse<Opened>("CHANGES.RESULT", "The detail levels or tinted pictures of this map can't be made the same on this PC, so it was not opened. Both of you need the same version of EchoConstruct.");

    if (stopped()) return cancelled();
    if (!fs::create_directories(folder, ec)) return refuse<Opened>("CHANGES.WRITE", "The folder " + path_utf8(folder) + " can't be made.");
    ScratchFolder  unfinished(folder);
    const fs::path project = folder / path_from_utf8(path_utf8(folder.filename()) + ".emk2");
    if (const Status own = put_own_files(members, folder, project); !own.ok()) return failed<Opened>(own);
    if (const Bytes* text = member(members, kMode)) {
        Result<model::mode::ModeSpec> mode = model::mode::load_mode(std::string_view(reinterpret_cast<const char*>(text->data()), text->size()));
        if (!mode.has_value() || !mode.value().rules.empty()) return damaged<Opened>();
        write_mode_sidecar(project, mode.value());
    }
    EditorSession::LightingRecord lighting = base.lighting;
    lighting.quality = head.quality;
    const Status saved = persist::save(map.doc, map.settings, {}, map.carried, map.graphs, project, map.level_script_host,
                                       [&](std::ostream& to) { lighting(to); }, {}, map.minted_events);
    if (!saved.ok()) return failed<Opened>(saved);
    if (here.cancel && !here.cancel->finish()) return cancelled();
    // The base's scripts were made here, from this PC's game: only the sender's are somebody else's.
    std::vector<std::string> known;
    for (const persist::ScriptGraphText& script : base.content.graphs) known.push_back(script_id(script));
    for (const auto& [asset, id] : game_script_ids(base.content.doc)) known.push_back(id);
    note_known_scripts(known);
    unfinished.keep();
    Opened opened{project, {note("CHANGES.LIGHTING", "Finished lighting isn't sent along. Finish it again in Lighting.")}};
    if (head.launch_arguments)
        opened.notes.push_back(note("CHANGES.LAUNCH", "This map came with launch arguments of its own. They were not taken over: Play starts the game with yours. Ask the map's author if it needs any."));
    return Result<Opened>(std::move(opened));
}

// What lies beside the saved map: the file takes it, or a note says what stays here.
void take_from_beside(const fs::path& project, ChangesFileRequest& request) {
    if (project.empty()) {
        request.info = new_map_info();
        request.notes.push_back(note("CHANGES.NOT_SAVED", "This map was never saved, so its info, picture, Scene list folders, camera bookmarks and rulers are not in the file."));
        return;
    }
    const Result<PublishInfo> info = read_publish_info(project);
    if (info.has_value()) request.info = info.value();
    for (const Diagnostic& d : info.diagnostics()) request.notes.push_back(note("CHANGES.INFO", d.message));
    request.picture = read_thumbnail(project);
    const Bytes scene = text_of(scene_data_path(project)), rulers = text_of(rulers_path(project));
    request.scene = parse_scene_data({reinterpret_cast<const char*>(scene.data()), scene.size()});
    if (!rulers.empty() && parse_rulers({reinterpret_cast<const char*>(rulers.data()), rulers.size()}, request.rulers) != RulersRead::Ok)
        request.notes.push_back(note("CHANGES.RULERS", "The map's rulers can't be read, so they are not in the file."));

    const std::string own = path_utf8(project.filename());
    for (const fs::path& file : project_sidecars(project)) {
        const std::string name = path_utf8(file.filename());
        if (!name.starts_with(own + ".")) continue;
        const ProjectPart* part = find_project_part(PartPlace::Beside, std::string_view(name).substr(own.size()));
        if (part == nullptr || part->own_work) request.notes.push_back(note("CHANGES.PART_LEFT_OUT", "\"" + name + "\", which is kept beside the map, is not in the file."));
    }
}

}  // namespace

Result<ChangesFileRequest> changes_file_request(const EditorController& c, EditOps ops, fs::path templates) {
    Result<MapComparison> comparison = comparison_of(c, std::move(ops), std::move(templates));
    if (!comparison.has_value()) return failed<ChangesFileRequest>(comparison);
    ChangesFileRequest request;
    request.notes.assign(comparison.diagnostics().begin(), comparison.diagnostics().end());
    request.comparison = std::move(comparison.value());
    request.imports = c.import_sources();
    request.pictures = c.texture_sources();
    request.sounds = c.session().custom_sounds();
    request.labels = c.editor_labels();
    request.mode = c.session().mode_to_save(c.session().mode_spec());
    take_back_editor_limit(request.mode, request.mode.rules, c.session().settings().level_name);
    request.quality = c.session().bake_quality();
    take_from_beside(c.session().project_path(), request);
    const mated::MaterialSidecar& mixed = mated::sidecar(c);
    if (!mixed.recipes.empty() || !mixed.layers.empty())
        request.notes.push_back(note("CHANGES.LAYERS", "The layers of mixed materials stay on this PC. The finished materials are in the file."));
    return Result<ChangesFileRequest>(std::move(request));
}

// Readers below throw on some damage (a name that isn't UTF-8, a size no memory holds); a file from outside must not end the editor.
Result<ChangesFileWritten> write_changes_file(ChangesFileRequest request, const fs::path& out, std::shared_ptr<const MapBase> kept) {
    try {
        return write_file(request, out, std::move(kept));
    } catch (const std::exception&) {
        return refuse<ChangesFileWritten>("CHANGES.WRITE", "The map could not be written as a file of changes.");
    }
}

Result<ChangesFileOpened> open_changes_file(const fs::path& file, const fs::path& folder, const LocalGame& here) {
    try {
        return open_file(file, folder, here);
    } catch (const std::exception&) {
        return damaged<ChangesFileOpened>();
    }
}

}  // namespace echo::ui
