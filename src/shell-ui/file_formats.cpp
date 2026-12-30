// F3 (FW-FILES, design 2.3): the format registry, the one text check, the JSON field schema and the level's file
// list the File Editor and the agent share.
#include <echo/foundation/primitives.hpp>
#include <ui/file_formats.hpp>

#include <algorithm>
#include <charconv>
#include <cmath>
#include <fstream>
#include <iterator>
#include <optional>
#include <system_error>
#include <unordered_map>

#include <echo/codecs/level_table_patches.hpp>
#include <ui/file_edits.hpp>
#include <ui/game_rules.hpp>
#include <ui/session.hpp>

namespace echo::ui::files {
namespace {

namespace fs = std::filesystem;

std::string g_mutant;

Diagnostic blocking(std::string code, std::string message, std::string subject = {}) {
    return Diagnostic{Severity::Blocking, std::move(code), std::move(message), std::move(subject), {}};
}

struct Registry {
    std::vector<FormatAdapter> accepted;
    std::vector<FormatAdapter> refused;
    std::vector<std::string>   refusals;
};

Registry& registry() {
    static Registry r;
    return r;
}

struct GlobRow {
    std::vector<std::string> segments;   // "*" matches any one segment
    detail::SchemaRow        row;
};

struct FileSchema {
    std::unordered_map<std::string, detail::SchemaRow> exact;
    std::vector<GlobRow>                               globs;
};

std::unordered_map<std::string, FileSchema>& schema() {
    static std::unordered_map<std::string, FileSchema> s;
    return s;
}

std::vector<std::string> split(std::string_view text, char sep) {
    std::vector<std::string> out;
    std::size_t              start = 0;
    while (true) {
        const std::size_t end = text.find(sep, start);
        out.emplace_back(text.substr(start, end == std::string_view::npos ? std::string_view::npos : end - start));
        if (end == std::string_view::npos) return out;
        start = end + 1;
    }
}

bool glob_matches(const std::vector<std::string>& glob, std::string_view path) {
    std::size_t start = 0;
    for (std::size_t i = 0; i < glob.size(); ++i) {
        if (start > path.size()) return false;
        const std::size_t      end = path.find('/', start);
        const std::string_view segment = path.substr(start, end == std::string_view::npos ? std::string_view::npos : end - start);
        if (glob[i] != "*" && glob[i] != segment) return false;
        const bool last = i + 1 == glob.size();
        if (last != (end == std::string_view::npos)) return false;
        start = end == std::string_view::npos ? path.size() + 1 : end + 1;
    }
    return true;
}

std::optional<FieldRow::Kind> kind_from_text(std::string_view text) {
    if (text == "int") return FieldRow::Kind::Int;
    if (text == "real") return FieldRow::Kind::Real;
    if (text == "bool") return FieldRow::Kind::Bool;
    if (text == "text") return FieldRow::Kind::Text;
    if (text == "symbol") return FieldRow::Kind::Symbol;
    return std::nullopt;
}

// An empty column is a bound nobody sourced: it stays unknown, never 0. False when the column is not a number.
bool read_bound(std::string_view text, std::optional<double>& bound) {
    bound.reset();
    if (text.empty()) return true;
    double value = 0;
    const auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (ec != std::errc{} || end != text.data() + text.size() || !std::isfinite(value)) return false;
    bound = value;
    return true;
}

// Columns: file, path, label, unit, kind, min, max, tooltip. '#' starts a comment line.
void read_schema_file(const fs::path& path, std::unordered_map<std::string, FileSchema>& into, std::vector<Diagnostic>& errors) {
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        errors.push_back(blocking("FILE.SCHEMA.UNREADABLE", "The field table " + path_utf8(path) + " could not be read. Reinstall the editor to restore it."));
        return;
    }
    const std::string where = echo::path_utf8(path.filename());
    std::string       line;
    for (int number = 1; std::getline(in, line); ++number) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line.front() == '#') continue;
        const std::string at = where + " line " + std::to_string(number);
        std::vector<std::string> cols = split(line, '\t');
        if (cols.size() < 7 || cols.size() > 8) {
            errors.push_back(blocking("FILE.SCHEMA.COLUMNS", at + " has " + std::to_string(cols.size()) +
                                                                 " columns; a field row is file, path, label, unit, kind, min, max, tooltip."));
            continue;
        }
        cols.resize(8);
        const std::optional<FieldRow::Kind> kind = kind_from_text(cols[4]);
        std::optional<double>               min;
        std::optional<double>               max;
        const bool                          numbers = read_bound(cols[5], min) && read_bound(cols[6], max);
        if (cols[0].empty() || cols[1].empty() || cols[2].empty()) {
            errors.push_back(blocking("FILE.SCHEMA.EMPTY", at + " needs a file name, a path and a label."));
            continue;
        }
        if (!kind) {
            errors.push_back(blocking("FILE.SCHEMA.KIND", at + " has kind '" + cols[4] + "'; use int, real, bool, text or symbol."));
            continue;
        }
        if (!numbers) {
            errors.push_back(blocking("FILE.SCHEMA.NUMBER", at + ": min and max are each a number, or empty where no bound is sourced."));
            continue;
        }
        if (min && max && *min > *max && !detail::files_mutant("minmax-accepted")) {
            errors.push_back(blocking("FILE.SCHEMA.RANGE", at + ": min " + cols[5] + " is greater than max " + cols[6] + " for '" + cols[2] + "'."));
            continue;
        }
        detail::SchemaRow row{cols[2], cols[3], cols[7], *kind, min, max};
        FileSchema&       file = into[cols[0]];
        if (cols[1].find('*') != std::string::npos) {
            file.globs.push_back({split(cols[1], '/'), std::move(row)});
        } else if (!file.exact.emplace(cols[1], std::move(row)).second) {
            errors.push_back(blocking("FILE.SCHEMA.DUPLICATE", at + " repeats the row for " + cols[0] + " " + cols[1] + "."));
        }
    }
}

}  // namespace

namespace detail {

bool files_mutant(std::string_view mutant) { return !g_mutant.empty() && g_mutant == mutant; }

const SchemaRow* schema_row(std::string_view file_name, std::string_view path) {
    const auto file = schema().find(std::string(file_name));
    if (file == schema().end()) return nullptr;
    if (const auto it = file->second.exact.find(std::string(path)); it != file->second.exact.end()) return &it->second;
    for (const GlobRow& glob : file->second.globs) {
        if (glob_matches(glob.segments, path)) return &glob.row;
    }
    return nullptr;
}

}  // namespace detail

void set_files_mutant_for_test(std::string_view mutant) { g_mutant = std::string(mutant); }

FormatRegistration::FormatRegistration(const FormatAdapter& adapter) {
    Registry&   r = registry();
    std::string why;
    if (adapter.id.empty() || adapter.claims == nullptr || adapter.rows == nullptr) {
        why = "has no id, claims or rows";
    } else if (adapter.access == Access::ReadOnly && adapter.set != nullptr) {
        why = "is read-only but has a write";
    } else if (adapter.access == Access::Editable && adapter.set == nullptr) {
        why = "is editable but has no write";
    } else if (std::ranges::any_of(r.accepted, [&](const FormatAdapter& a) { return a.id == adapter.id; })) {
        why = "repeats an id already registered";
    }
    if (why.empty()) {
        r.accepted.push_back(adapter);
        return;
    }
    r.refused.push_back(adapter);
    r.refusals.push_back("The file format '" + std::string(adapter.title.empty() ? adapter.id : adapter.title) + "' " + why + ".");
}

const FormatAdapter* format_for(u64 resource_type) {
    detail::link_viewers();
    Registry& r = registry();
    for (const FormatAdapter& a : r.accepted) {
        if (a.claims(resource_type)) return &a;
    }
    if (detail::files_mutant("viewer-writes")) {
        for (const FormatAdapter& a : r.refused) {
            if (a.claims != nullptr && a.claims(resource_type)) return &a;
        }
    }
    return nullptr;
}

std::vector<std::string> format_registration_refusals() { return registry().refusals; }

u64 json_resource_type() noexcept {
    static const u64 type = static_cast<u64>(rad_hash(codecs::kJsonResourceType));
    return type;
}

Status check_file_text(std::string_view body, std::string_view file_name) {
    if (detail::files_mutant("invalid-saved")) return Status{};
    const std::string subject(file_name);
    if (std::optional<std::string> why = unreadable_text(body)) return Status({blocking("FILE.TEXT.UNREADABLE", "'" + subject + "' " + *why, subject)});
    const JsonCheck check = check_json(body);
    if (check.ok) return Status{};
    return Status({blocking("FILE.JSON.SYNTAX",
                            "'" + subject + "' is not valid JSON at line " + std::to_string(check.line) + ", column " + std::to_string(check.column) + ": " +
                                check.message + ". Fix the text, or press \"Go back to before the mistake\".",
                            subject)});
}

Status load_json_schema(const fs::path& data_dir) {
    std::unordered_map<std::string, FileSchema> loaded;
    std::vector<Diagnostic>                      errors;
    const fs::path                               files = data_dir / "files";
    read_schema_file(files / "json_fields.tsv", loaded, errors);
    std::error_code ec;
    std::vector<fs::path> fragments;
    for (const fs::directory_entry& e : fs::directory_iterator(files / "json_fields.d", ec)) {
        if (e.is_regular_file(ec) && e.path().extension() == ".tsv") fragments.push_back(e.path());
    }
    std::ranges::sort(fragments);
    for (const fs::path& fragment : fragments) read_schema_file(fragment, loaded, errors);
    if (!errors.empty()) return Status(std::move(errors));
    schema() = std::move(loaded);
    return Status{};
}

std::vector<ViewerFile> viewer_files(const model::CarriedSet& carried, u64 level_symbol) {
    std::vector<ViewerFile> out;
    for (const model::CarriedFile& file : carried.files) {
        const u64            type = static_cast<u64>(file.type);
        const FormatAdapter* format = type == json_resource_type() ? nullptr : format_for(type);
        if (format == nullptr || format->access != Access::ReadOnly) continue;
        out.push_back({file.name != 0 ? file.name : level_symbol, {}, format, file.locator});
    }
    return out;
}

u64 level_symbol(const EditorSession& session) { return static_cast<u64>(rad_hash(session.settings().level_name)); }

std::vector<ViewerFile> viewer_files(const EditorSession& session) {
    const u64               level = level_symbol(session);
    std::vector<ViewerFile> out = viewer_files(session.carried(), level);
    for (ViewerFile& f : out) {
        const std::string_view known = session.names().lookup(f.resource);
        if (!known.empty()) {
            f.name = std::string(known);
        } else if (f.resource == level) {
            f.name = std::string(f.format->title) + " of " + session.settings().level_name;
        } else {
            f.name = std::string(f.format->title) + " (a file with no recovered name)";
        }
    }
    return out;
}

Result<std::vector<FieldRow>> viewer_rows(const fs::path& corpus, const ViewerFile& file) {
    std::ifstream in(corpus / path_from_utf8(file.locator), std::ios::binary);
    if (!in) {
        return Result<std::vector<FieldRow>>({blocking("FILE.VIEWER.UNREADABLE", "'" + file.name + "' could not be read from the game files.", file.name)});
    }
    const std::vector<u8> bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    return file.format->rows(bytes, file.name);
}

std::vector<u64> level_json_files(const EditorSession& session) {
    std::vector<u64> out = read_balance_list(session.document());
    const std::vector<u64> configs = codecs::json_config_assets(session.document());
    out.insert(out.end(), configs.begin(), configs.end());
    for (const auto& [hash, edit] : session.file_edits()) out.push_back(hash);
    std::erase_if(out, [](u64 hash) { return hash == 0 || hash == ~u64{0}; });
    std::ranges::sort(out);
    const auto [first, last] = std::ranges::unique(out);
    out.erase(first, last);
    return out;
}

bool references_file(std::span<const u64> json_files, const model::CarriedSet& carried, u64 level_symbol, u64 resource) {
    if (detail::files_mutant("open-unreferenced")) return true;
    if (resource == 0) return false;
    if (std::ranges::find(json_files, resource) != json_files.end()) return true;
    return std::ranges::any_of(viewer_files(carried, level_symbol), [&](const ViewerFile& f) { return f.resource == resource; });
}

std::string json_file_title(const EditorSession& session, u64 hash) {
    const std::string_view known = session.names().lookup(hash);
    if (!known.empty()) return std::string(known);
    if (const auto e = session.file_edits().find(hash); e != session.file_edits().end() && !e->second.source_path.empty()) {
        return path_utf8(path_from_utf8(e->second.source_path).stem());
    }
    Result<codecs::JsonResource> stock = read_stock_json(session.corpus(), hash, {});
    if (stock.has_value() && !stock.value().source_path.empty()) {
        std::string source = stock.value().source_path;
        std::ranges::replace(source, '\\', '/');
        return path_utf8(path_from_utf8(source).stem());
    }
    return "a JSON file with no recovered name";
}

bool level_references(const EditorSession& session, u64 resource) {
    if (!session.is_open()) return false;
    return references_file(level_json_files(session), session.carried(), level_symbol(session), resource);
}

}  // namespace echo::ui::files
