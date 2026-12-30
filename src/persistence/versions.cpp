#include <echo/persistence/versions.hpp>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <charconv>
#include <ctime>
#include <fstream>
#include <iterator>
#include <system_error>

namespace echo::persist {
namespace fs = std::filesystem;
namespace {

constexpr std::string_view kNoteSuffix = ".version.json";

std::atomic<u64> g_generation{0};

Diagnostic blocking(std::string code, std::string message, const fs::path& path) {
    return {Severity::Blocking, std::move(code), std::move(message), path_utf8(path), {}};
}

std::string_view kind_text(VersionKind kind) {
    switch (kind) {
        case VersionKind::Manual: return "manual";
        case VersionKind::Export: return "export";
        case VersionKind::BeforeRestore: return "before_restore";
    }
    return "manual";
}

VersionKind kind_of(std::string_view text) {
    if (text == "export") return VersionKind::Export;
    if (text == "before_restore") return VersionKind::BeforeRestore;
    return VersionKind::Manual;
}

std::string json_escape(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    for (const char ch : text) {
        const auto c = static_cast<unsigned char>(ch);
        if (ch == '"' || ch == '\\') {
            out += '\\';
            out += ch;
        } else if (c < 0x20) {
            constexpr char kHex[] = "0123456789abcdef";
            out += "\\u00";
            out += kHex[c >> 4];
            out += kHex[c & 0xf];
        } else {
            out += ch;
        }
    }
    return out;
}

// The note is ours and one line; this reads the fields it writes and nothing more.
std::optional<std::string> note_string(std::string_view note, std::string_view key) {
    const std::string tag = "\"" + std::string(key) + "\":\"";
    const std::size_t at = note.find(tag);
    if (at == std::string_view::npos) return std::nullopt;
    std::string out;
    for (std::size_t i = at + tag.size(); i < note.size(); ++i) {
        const char ch = note[i];
        if (ch == '"') return out;
        if (ch != '\\') {
            out += ch;
            continue;
        }
        if (++i >= note.size()) return std::nullopt;
        if (note[i] != 'u') {
            out += note[i];
            continue;
        }
        unsigned code = 0;
        if (i + 4 >= note.size() || std::from_chars(note.data() + i + 1, note.data() + i + 5, code, 16).ec != std::errc{}) return std::nullopt;
        out += static_cast<char>(code);
        i += 4;
    }
    return std::nullopt;
}

std::optional<u64> note_number(std::string_view note, std::string_view key) {
    const std::string tag = "\"" + std::string(key) + "\":";
    const std::size_t at = note.find(tag);
    if (at == std::string_view::npos) return std::nullopt;
    u64 value = 0;
    const char* first = note.data() + at + tag.size();
    if (std::from_chars(first, note.data() + note.size(), value).ec != std::errc{}) return std::nullopt;
    return value;
}

fs::path note_path(const fs::path& version) { return fs::path(version) += std::string(kNoteSuffix); }

// The version file and every file named after it ("<version>.rules", the note, ...).
std::vector<fs::path> version_files(const fs::path& version) {
    std::vector<fs::path> files;
    std::error_code ec;
    if (fs::is_regular_file(version, ec)) files.push_back(version);
    const std::wstring prefix = version.filename().wstring() + L".";
    for (fs::directory_iterator it(version.parent_path(), ec), end; !ec && it != end; it.increment(ec)) {
        if (it->path().filename().wstring().starts_with(prefix)) files.push_back(it->path());
    }
    return files;
}

u64 bytes_of(const fs::path& version) {
    u64 total = 0;
    for (const fs::path& file : version_files(version)) {
        std::error_code ec;
        const auto size = fs::file_size(file, ec);
        if (!ec) total += size;
    }
    return total;
}

u64 file_hash(const fs::path& file) {
    std::ifstream in(file, std::ios::binary);
    u64 hash = 0xcbf29ce484222325ull;
    char buffer[1 << 16];
    while (in.read(buffer, sizeof(buffer)) || in.gcount() > 0) {
        for (std::streamsize i = 0; i < in.gcount(); ++i) hash = (hash ^ static_cast<unsigned char>(buffer[i])) * 0x100000001b3ull;
    }
    return hash;
}

void remove_version(const fs::path& version) {
    ++g_generation;
    for (const fs::path& file : version_files(version)) {
        std::error_code ec;
        fs::remove(file, ec);
    }
}

std::string utc_now(std::string_view format) {
    const std::time_t now = std::time(nullptr);
    std::tm utc{};
    gmtime_s(&utc, &now);
    char text[32]{};
    std::strftime(text, sizeof(text), std::string(format).c_str(), &utc);
    return text;
}

fs::path free_version_path(const fs::path& dir, const std::string& stem, const fs::path& ext) {
    std::error_code ec;
    fs::path path = dir / path_from_utf8(stem + path_utf8(ext));
    for (int n = 2; fs::exists(path, ec) || fs::exists(note_path(path), ec); ++n) {
        path = dir / path_from_utf8(stem + "-" + std::to_string(n) + path_utf8(ext));
    }
    return path;
}

bool is_version_file(const fs::path& file, const fs::path& ext) {
    return file.extension() == ext && !file.filename().wstring().starts_with(L".");
}

VersionInfo read_info(const fs::path& version) {
    VersionInfo info;
    info.file = version;
    info.label = path_utf8(version.stem());
    std::ifstream in(note_path(version), std::ios::binary);
    const std::string note((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    if (std::optional<std::string> label = note_string(note, "label")) info.label = std::move(*label);
    if (std::optional<std::string> kind = note_string(note, "kind")) info.kind = kind_of(*kind);
    if (std::optional<std::string> saved = note_string(note, "saved")) info.saved_utc = std::move(*saved);
    if (std::optional<std::string> text = note_string(note, "note")) info.note = std::move(*text);
    info.content_hash = note_number(note, "hash").value_or(0);
    info.bytes = bytes_of(version);
    return info;
}

// `project_bytes` is the size the version had when it was saved (the note's own size is not part of it).
std::string note_json(const VersionInfo& info, u64 project_bytes) {
    std::string json = "{\"label\":\"" + json_escape(info.label) + "\",\"kind\":\"" + std::string(kind_text(info.kind)) +
                       "\",\"hash\":" + std::to_string(info.content_hash) + ",\"bytes\":" + std::to_string(project_bytes) +
                       ",\"saved\":\"" + info.saved_utc + "\"";
    if (!info.note.empty() && !g_mutant_version_note_dropped) json += ",\"note\":\"" + json_escape(info.note) + "\"";
    return json + "}\n";
}

// Another map in the folder may own what lies loose there.
bool only_map_in_folder(const fs::path& project) {
    std::error_code ec;
    for (fs::directory_iterator it(project.parent_path(), ec), end; !ec && it != end; it.increment(ec)) {
        const fs::path& file = it->path();
        if (_wcsicmp(file.extension().c_str(), project.extension().c_str()) == 0 && _wcsicmp(file.filename().c_str(), project.filename().c_str()) != 0) return false;
    }
    return !ec;
}

// The map's own folder, the loose versions, and for the only map also what it kept under an earlier name.
std::vector<fs::path> version_folders(const fs::path& project) {
    const fs::path        own = versions_dir(project), loose = own.parent_path();
    std::vector<fs::path> folders{own, loose};
    std::error_code       ec;
    if (!only_map_in_folder(project)) return folders;
    for (fs::directory_iterator it(loose, ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code type;
        if (it->is_directory(type) && _wcsicmp(it->path().filename().c_str(), own.filename().c_str()) != 0) folders.push_back(it->path());
    }
    return folders;
}

void prune_exports(const fs::path& project) {
    std::size_t    kept = 0;
    const fs::path own = versions_dir(project);
    for (const VersionInfo& v : list_versions(project)) {
        if (v.kind != VersionKind::Export || v.file.parent_path() != own) continue;
        if (++kept > kKeptExportVersions) remove_version(v.file);
    }
}

}  // namespace

u64 versions_generation() noexcept { return g_generation.load(); }

fs::path versions_dir(const fs::path& project) { return project.parent_path() / ".versions" / project.stem(); }

std::string version_slug(std::string_view label) {
    std::string slug;
    for (const char ch : label) {
        const auto c = static_cast<unsigned char>(ch);
        if (std::isalnum(c) && c < 0x80) {
            slug += static_cast<char>(std::tolower(c));
        } else if (!slug.empty() && slug.back() != '-') {
            slug += '-';
        }
        if (slug.size() >= 40) break;
    }
    while (!slug.empty() && slug.back() == '-') slug.pop_back();
    return slug.empty() ? "version" : slug;
}

Result<VersionInfo> save_version(const fs::path& project, std::string_view label, VersionKind kind, const ProjectWriter& write) {
    if (project.empty()) {
        return std::vector{blocking("PRJ.VERSION.UNSAVED", "Save the map first: a version is kept beside the map's file.", project)};
    }
    const fs::path dir = versions_dir(project);
    std::error_code ec;
    fs::create_directories(dir, ec);
    if (ec) return std::vector{blocking("PRJ.VERSION.WRITE", "The versions folder could not be made: " + path_utf8(dir) + " (" + ec.message() + ").", dir)};

    const fs::path file = free_version_path(dir, utc_now("%Y%m%d-%H%M%S") + "-" + version_slug(label), project.extension());
    Status written = g_mutant_skip_version_write ? Status{} : write(file);
    if (!written.ok() || !fs::is_regular_file(file, ec)) {
        remove_version(file);
        Status refused;
        refused.add(blocking("PRJ.VERSION.WRITE", "The version could not be written to " + path_utf8(file) + ".", file));
        for (const Diagnostic& d : written.diagnostics()) refused.add(d);
        return std::vector<Diagnostic>(refused.diagnostics().begin(), refused.diagnostics().end());
    }

    VersionInfo info;
    info.file = file;
    info.label = label.empty() ? std::string("Version") : std::string(label);
    info.kind = kind;
    info.content_hash = file_hash(file);
    info.saved_utc = utc_now("%Y-%m-%d %H:%M:%S");
    const u64 project_bytes = bytes_of(file);
    const std::string note = note_json(info, project_bytes);
    {
        std::ofstream out(note_path(file), std::ios::binary | std::ios::trunc);
        out << note;
        out.flush();
        if (!out) {
            out.close();
            remove_version(file);
            return std::vector{blocking("PRJ.VERSION.WRITE", "The version's note could not be written to " + path_utf8(note_path(file)) +
                                                                 "; the disk may be full or read-only.", file)};
        }
    }
    info.bytes = bytes_of(file);
    ++g_generation;
    if (kind == VersionKind::Export) prune_exports(project);
    return info;
}

Result<std::optional<VersionInfo>> save_export_version(const fs::path& project, const ProjectWriter& write) {
    const std::vector<VersionInfo> before = list_versions(project);
    Result<VersionInfo> saved = save_version(project, "Export", VersionKind::Export, write);
    if (!saved.ok()) return std::vector<Diagnostic>(saved.diagnostics().begin(), saved.diagnostics().end());
    if (!g_mutant_export_no_dedup && !before.empty() && before.front().content_hash == saved.value().content_hash) {
        remove_version(saved.value().file);
        return std::optional<VersionInfo>{};
    }
    return std::optional<VersionInfo>(std::move(saved.value()));
}

std::vector<VersionInfo> list_versions(const fs::path& project) {
    std::vector<std::pair<fs::file_time_type, VersionInfo>> found;
    if (project.empty()) return {};
    std::error_code ec;
    const fs::path ext = project.extension(), loose = versions_dir(project).parent_path();
    const bool     alone = only_map_in_folder(project);
    for (const fs::path& folder : version_folders(project)) {
        for (fs::directory_iterator it(folder, ec), end; !ec && it != end; it.increment(ec)) {
            std::error_code type;
            if (!it->is_regular_file(type) || !is_version_file(it->path(), ext)) continue;
            std::error_code time_ec;
            VersionInfo     info = read_info(it->path());
            if (!alone && folder == loose) info.label += " (may be another map's: it was kept for this whole folder)";
            found.emplace_back(fs::last_write_time(note_path(it->path()), time_ec), std::move(info));
        }
        ec.clear();
    }
    std::ranges::sort(found, [](const auto& a, const auto& b) {
        if (a.second.saved_utc != b.second.saved_utc) return a.second.saved_utc > b.second.saved_utc;
        if (a.first != b.first) return a.first > b.first;
        return a.second.file > b.second.file;
    });
    std::vector<VersionInfo> versions;
    versions.reserve(found.size());
    for (auto& [time, info] : found) versions.push_back(std::move(info));
    return versions;
}

Status set_version_note(const fs::path& version, std::string_view note) {
    std::error_code ec;
    if (!fs::is_regular_file(version, ec)) {
        return Status(std::vector{blocking("PRJ.VERSION.MISSING", "That version is no longer on disk: " + path_utf8(version) + ".", version)});
    }
    VersionInfo info = read_info(version);
    info.note = std::string(note);
    u64 project_bytes = 0;
    {
        std::ifstream in(note_path(version), std::ios::binary);
        const std::string old((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        project_bytes = note_number(old, "bytes").value_or(0);
    }
    // Written beside the note and renamed over it: a failed write leaves the old note as it was.
    const fs::path staged = fs::path(note_path(version)) += ".new";
    {
        std::ofstream out(staged, std::ios::binary | std::ios::trunc);
        out << note_json(info, project_bytes);
        out.flush();
        if (!out) ec = std::make_error_code(std::errc::io_error);
    }
    if (!ec) fs::rename(staged, note_path(version), ec);
    if (ec) {
        std::error_code ignored;
        fs::remove(staged, ignored);
        return Status(std::vector{blocking("PRJ.VERSION.WRITE", "The version's note could not be saved; the disk may be full or read-only.", version)});
    }
    ++g_generation;
    return {};
}

u64 versions_bytes(const fs::path& project) {
    u64 total = 0;
    std::error_code ec;
    if (project.empty()) return 0;
    for (const fs::path& folder : version_folders(project)) {
        for (fs::directory_iterator it(folder, ec), end; !ec && it != end; it.increment(ec)) {
            std::error_code size_ec;
            if (it->is_regular_file(size_ec)) total += it->file_size(size_ec);
        }
        ec.clear();
    }
    return total;
}

Status restore_version(const fs::path& project, const fs::path& version, const ProjectWriter& backup, const VersionOpener& open) {
    std::error_code ec;
    if (!fs::is_regular_file(version, ec)) {
        return Status(std::vector{blocking("PRJ.VERSION.MISSING", "That version is no longer on disk: " + path_utf8(version) + ".", version)});
    }
    if (!g_mutant_restore_no_backup) {
        Result<VersionInfo> saved = save_version(project, kBeforeRestoreLabel, VersionKind::BeforeRestore, backup);
        if (!saved.ok()) {
            Status refused(std::vector{blocking("PRJ.VERSION.BACKUP",
                                                "Restore stopped before changing anything: the current work could not be kept as a "
                                                "\"Before restore\" version first.",
                                                project)});
            for (const Diagnostic& d : saved.diagnostics()) refused.add(d);
            return refused;
        }
    }
    return open(version);
}

}  // namespace echo::persist
