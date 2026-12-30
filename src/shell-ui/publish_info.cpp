#include <ui/publish_info.hpp>

#include <algorithm>
#include <atomic>
#include <cctype>

namespace echo::ui {
namespace fs = std::filesystem;

bool g_publish_mutant_drop_thumbnail = false;
bool g_publish_mutant_version_stuck = false;

namespace {

std::atomic<u64> g_publish_generation{0};

Diagnostic publish_refusal(std::string code, std::string message) {
    return {Severity::Blocking, "UI.PUBLISH." + std::move(code), std::move(message), {}, {}};
}

// One value per line: a tab, a newline or a backslash in a field is written escaped.
std::string escaped(std::string_view text) {
    std::string out;
    for (char c : text) {
        if (c == '\\') out += "\\\\";
        else if (c == '\t') out += "\\t";
        else if (c == '\n') out += "\\n";
        else if (c != '\r') out += c;
    }
    return out;
}

std::string unescaped(std::string_view text) {
    std::string out;
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (text[i] != '\\' || i + 1 == text.size()) {
            out += text[i];
            continue;
        }
        const char next = text[++i];
        out += next == 't' ? '\t' : next == 'n' ? '\n' : next;
    }
    return out;
}

std::string_view trimmed(std::string_view text) {
    while (!text.empty() && std::isspace(static_cast<unsigned char>(text.front())) != 0) text.remove_prefix(1);
    while (!text.empty() && std::isspace(static_cast<unsigned char>(text.back())) != 0) text.remove_suffix(1);
    return text;
}

bool same_ignoring_case(std::string_view a, std::string_view b) {
    return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin(), [](char x, char y) {
               return std::tolower(static_cast<unsigned char>(x)) == std::tolower(static_cast<unsigned char>(y));
           });
}

bool has_control(std::string_view text) {
    return std::any_of(text.begin(), text.end(), [](char c) { return static_cast<unsigned char>(c) < 0x20; });
}

Status check_thumbnail(std::span<const u8> png) {
    const std::optional<dist::PngSize> size = dist::png_size(png);
    if (!size) return Status({publish_refusal("THUMBNAIL_NOT_PNG", "That file is not a PNG picture. Choose a .png file, or use the view.")});
    if (size->width == 0 || size->height == 0 || size->width > dist::kMaxThumbnailSide || size->height > dist::kMaxThumbnailSide
        || png.size() > dist::kMaxThumbnailBytes) {
        return Status({publish_refusal("THUMBNAIL_TOO_BIG", "The picture must be at most 2048 x 2048 pixels and 4 MB.")});
    }
    return {};
}

fs::path beside(const fs::path& project, std::string_view name) {
    fs::path file = project;
    file += ".";
    file += name;
    return file;
}

// The files a map without its own shares with its folder: how every map was stored before each had its own.
fs::path shared_file(const fs::path& project, std::string_view name) { return project.parent_path() / name; }

bool has_own_info(const fs::path& project) {
    std::error_code ec;
    return fs::exists(beside(project, kPublishInfoFile), ec);
}

Status write_own_info(const fs::path& project, const PublishInfo& info) {
    const std::string text = serialize_publish_info(info);
    note_publish_changed();
    return fs_bytes::write_all_bytes(beside(project, kPublishInfoFile), std::span(reinterpret_cast<const u8*>(text.data()), text.size()));
}

}  // namespace

std::string serialize_publish_info(const PublishInfo& info) {
    std::string out = "# EchoConstruct map info: key<TAB>value\n";
    const auto line = [&out](std::string_view key, std::string_view value) {
        out += key;
        out += '\t';
        out += escaped(value);
        out += '\n';
    };
    line("title", info.title);
    line("author", info.author);
    line("version", info.version);
    line("description", info.description);
    line("tags", join_tags(info.tags));
    line("auto_bump", info.auto_bump ? "1" : "0");
    line("last_exported", info.last_exported);
    return out;
}

PublishInfo parse_publish_info(std::string_view text) {
    PublishInfo info;
    while (!text.empty()) {
        const std::size_t end = std::min(text.find('\n'), text.size());
        std::string_view  row = text.substr(0, end);
        text.remove_prefix(std::min(end + 1, text.size()));
        if (!row.empty() && row.back() == '\r') row.remove_suffix(1);
        const std::size_t tab = row.find('\t');
        if (row.empty() || row.front() == '#' || tab == std::string_view::npos) continue;
        const std::string_view key = row.substr(0, tab);
        std::string            value = unescaped(row.substr(tab + 1));
        if (key == "title") info.title = std::move(value);
        else if (key == "author") info.author = std::move(value);
        else if (key == "version") info.version = std::move(value);
        else if (key == "description") info.description = std::move(value);
        else if (key == "tags") info.tags = parse_tags(value);
        else if (key == "auto_bump") info.auto_bump = value != "0";
        else if (key == "last_exported") info.last_exported = std::move(value);
    }
    return info;
}

PublishInfo new_map_info() {
    PublishInfo info;
    info.version = "1.0";
    return info;
}

Result<PublishInfo> read_publish_info(const fs::path& project) {
    if (project.empty()) return new_map_info();
    const fs::path  file = has_own_info(project) ? beside(project, kPublishInfoFile) : shared_file(project, kPublishInfoFile);
    std::error_code ec;
    if (!fs::exists(file, ec)) return PublishInfo{};
    Result<std::vector<u8>> bytes = fs_bytes::read_all_bytes(file);
    if (!bytes.has_value()) {
        return Result<PublishInfo>(std::vector{publish_refusal("READ", "The map info (publish.tsv) beside the project could not be read.")});
    }
    const std::vector<u8>& b = bytes.value();
    return parse_publish_info(std::string_view(reinterpret_cast<const char*>(b.data()), b.size()));
}

Status own_publish_info(const fs::path& project) {
    if (project.empty()) return Status({publish_refusal("NO_PROJECT", "Save the map first: its info is kept beside it.")});
    if (has_own_info(project)) return {};
    const Result<PublishInfo> info = read_publish_info(project);
    if (!info.has_value()) return Status(std::vector<Diagnostic>(info.diagnostics().begin(), info.diagnostics().end()));
    // The picture first: once the info file exists, the shared picture is no longer read.
    if (const fs::path picture = thumbnail_path(project); !picture.empty()) {
        std::error_code ec;
        fs::copy_file(picture, own_thumbnail_path(project), fs::copy_options::overwrite_existing, ec);
        if (ec) return Status({publish_refusal("THUMBNAIL_COPY", "The map's picture could not be copied beside the map: " + ec.message())});
    }
    return write_own_info(project, info.value());
}

Status write_publish_info(const fs::path& project, const PublishInfo& info) {
    if (Status owned = own_publish_info(project); !owned.ok()) return owned;
    return write_own_info(project, info);
}

Status carry_publish_info(const fs::path& from, const fs::path& to) {
    std::error_code ec;
    if (!from.empty() && fs::equivalent(from, to, ec)) return {};
    const auto lost = [](const std::string& why) {
        return Status({Diagnostic{Severity::Warning, "UI.SAVE.INFO", "The map saved, but its info for players could not be kept with it: " + why, {}, {}}});
    };
    const Result<PublishInfo> info = read_publish_info(from);
    if (!info.has_value()) return lost(info.diagnostics().front().message);
    ec.clear();
    if (const fs::path picture = thumbnail_path(from); picture.empty()) fs::remove(own_thumbnail_path(to), ec);
    else fs::copy_file(picture, own_thumbnail_path(to), fs::copy_options::overwrite_existing, ec);
    if (ec) return lost(ec.message());
    if (const Status written = write_own_info(to, info.value()); !written.ok()) return lost(written.diagnostics().front().message);
    return {};
}

bool is_publish_file(const fs::path& project, const fs::path& file) {
    return file.filename() == beside(project, kPublishInfoFile).filename() || file.filename() == own_thumbnail_path(project).filename();
}

std::string next_version(std::string_view version) {
    if (version.empty()) return "1";
    std::size_t digits = version.size();
    while (digits > 0 && std::isdigit(static_cast<unsigned char>(version[digits - 1])) != 0) --digits;
    if (digits == version.size()) return std::string(version) + ".1";
    std::string out(version);
    std::size_t at = out.size();
    while (at > digits && out[at - 1] == '9') out[--at] = '0';
    if (at == digits) out.insert(digits, 1, '1');
    else ++out[at - 1];
    return out;
}

std::string version_for_export(const PublishInfo& info) {
    const std::string current = info.version.empty() ? "1" : info.version;
    if (g_publish_mutant_version_stuck || !info.auto_bump || info.last_exported != current) return current;
    return next_version(current);
}

std::vector<std::string> parse_tags(std::string_view text) {
    std::vector<std::string> tags;
    while (!text.empty()) {
        const std::size_t      comma = std::min(text.find(','), text.size());
        const std::string_view tag = trimmed(text.substr(0, comma));
        text.remove_prefix(std::min(comma + 1, text.size()));
        if (tag.empty()) continue;
        if (std::none_of(tags.begin(), tags.end(), [tag](const std::string& t) { return same_ignoring_case(t, tag); })) {
            tags.emplace_back(tag);
        }
    }
    return tags;
}

std::string join_tags(std::span<const std::string> tags) {
    std::string out;
    for (const std::string& t : tags) out += (out.empty() ? "" : ", ") + t;
    return out;
}

std::vector<PublishNote> publish_notes(const PublishInfo& info, bool has_thumbnail) {
    std::vector<PublishNote> notes;
    const auto note = [&notes](std::string field, std::string text, bool blocking) {
        notes.push_back({std::move(field), std::move(text), blocking});
    };
    if (info.title.empty()) note("title", "No title yet: map lists show the map's file name instead.", false);
    else if (info.title.size() > dist::kMaxTitleLength || has_control(info.title)) note("title", "Keep the title to one line of at most 64 characters.", true);
    if (info.author.empty()) note("author", "No author yet: add your name or nickname so players know who made the map.", false);
    else if (info.author.size() > dist::kMaxAuthorLength || has_control(info.author)) note("author", "Keep the author to one line of at most 127 characters.", true);
    if (info.version.size() > dist::kMaxVersionLength || has_control(info.version)) {
        note("version", "Keep the version short, like 1 or 1.2 (at most 32 characters).", true);
    }
    if (info.description.size() > dist::kMaxDescriptionLength) note("description", "Shorten the description to at most 1000 characters.", true);
    if (info.tags.size() > dist::kMaxTags) note("tags", "Use at most 8 tags.", true);
    for (const std::string& tag : info.tags) {
        if (tag.size() > dist::kMaxTagLength || has_control(tag)) note("tags", "The tag \"" + tag + "\" is longer than 24 characters.", true);
    }
    if (!has_thumbnail) note("thumbnail", "No picture yet: the first Export takes one from the viewport, or choose Use this view.", false);
    return notes;
}

fs::path own_thumbnail_path(const fs::path& project) { return beside(project, kThumbnailFile); }

fs::path thumbnail_path(const fs::path& project) {
    if (project.empty()) return {};
    std::error_code ec;
    fs::path        file = has_own_info(project) ? own_thumbnail_path(project) : shared_file(project, kThumbnailFile);
    return fs::is_regular_file(file, ec) ? file : fs::path{};
}

Status set_thumbnail_from_file(const fs::path& project, const fs::path& picked) {
    if (project.empty()) return Status({publish_refusal("NO_PROJECT", "Save the map first: its picture is kept beside it.")});
    Result<std::vector<u8>> bytes = fs_bytes::read_all_bytes(picked);
    if (!bytes.has_value()) return Status({publish_refusal("THUMBNAIL_UNREADABLE", "That picture could not be read.")});
    if (Status valid = check_thumbnail(bytes.value()); !valid.ok()) return valid;
    if (Status owned = own_publish_info(project); !owned.ok()) return owned;
    note_publish_changed();
    return fs_bytes::write_all_bytes(own_thumbnail_path(project), bytes.value());
}

std::vector<u8> read_thumbnail(const fs::path& project) {
    const fs::path file = thumbnail_path(project);
    if (file.empty()) return {};
    Result<std::vector<u8>> bytes = fs_bytes::read_all_bytes(file);
    if (!bytes.has_value() || !check_thumbnail(bytes.value()).ok()) return {};
    return std::move(bytes.value());
}

ExportPublish export_publish(const PublishInfo& info, std::vector<u8> thumbnail_png) {
    return {info.title, info.version, info.description, info.tags, std::move(thumbnail_png)};
}

void apply_export_publish(dist::MapFile& map, const ExportPublish& publish, std::span<const u8> thumbnail) {
    if (!publish.version.empty()) map.version = publish.version;
    map.title = publish.title;
    map.description = publish.description;
    map.tags = publish.tags;
    map.thumbnail_png = g_publish_mutant_drop_thumbnail ? std::span<const u8>{} : thumbnail;
}

u64  publish_generation() noexcept { return g_publish_generation.load(); }
void note_publish_changed() noexcept { ++g_publish_generation; }

std::function<Status()>& publish_view_capture() {
    static std::function<Status()> capture;
    return capture;
}

}  // namespace echo::ui
