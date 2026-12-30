// F3 (FW-FILES, design 2.3): the Form view of a JSON file. Every scalar becomes a labelled row; an edit replaces only
// that scalar's bytes, so keys, order, spacing and every other number's spelling stay as the file has them.
#include <ui/file_formats.hpp>

#include <algorithm>
#include <charconv>
#include <cmath>
#include <optional>
#include <system_error>
#include <unordered_map>

#include <echo/document-model/game_rules.hpp>
#include <ui/file_edits.hpp>

namespace echo::ui::files {
namespace {

using Kind = FieldRow::Kind;

struct Scalar {
    std::string path;
    std::size_t offset{};
    std::size_t length{};
    Kind        kind{};
    bool        null{};
    bool        duplicate{};
};

Diagnostic blocking(std::string code, std::string message, std::string subject = {}) {
    return Diagnostic{Severity::Blocking, std::move(code), std::move(message), std::move(subject), {}};
}

// Walks text check_json accepted, so it only has to find where each value starts and ends.
class Walker {
public:
    explicit Walker(std::string_view text) : s_(text) {}

    std::vector<Scalar> run() {
        std::string path;
        skip_space();
        value(path);
        std::unordered_map<std::string_view, int> seen;
        for (const Scalar& sc : out_) ++seen[sc.path];
        for (Scalar& sc : out_) sc.duplicate = seen[sc.path] > 1;
        return std::move(out_);
    }

private:
    char peek() const { return i_ < s_.size() ? s_[i_] : '\0'; }

    void skip_space() {
        while (i_ < s_.size() && (s_[i_] == ' ' || s_[i_] == '\t' || s_[i_] == '\n' || s_[i_] == '\r')) ++i_;
    }

    // From the opening quote to one past the closing quote.
    std::size_t string_end(std::size_t at) const {
        std::size_t j = at + 1;
        while (j < s_.size() && s_[j] != '"') j += s_[j] == '\\' ? 2 : 1;
        return std::min(j + 1, s_.size());
    }

    static void append_segment(std::string& path, std::string_view raw) {
        if (!path.empty()) path += '/';
        for (const char c : raw) {
            if (c == '~') {
                path += "~0";
            } else if (c == '/') {
                path += "~1";
            } else {
                path += c;
            }
        }
    }

    void value(std::string& path) {
        const char c = peek();
        if (c == '{') {
            object(path);
        } else if (c == '[') {
            array(path);
        } else {
            scalar(path);
        }
    }

    void object(std::string& path) {
        ++i_;
        skip_space();
        while (i_ < s_.size() && peek() != '}') {
            const std::size_t key_end = string_end(i_);
            const std::size_t keep = path.size();
            append_segment(path, s_.substr(i_ + 1, key_end - i_ - 2));
            i_ = key_end;
            skip_space();
            ++i_;   // ':'
            skip_space();
            value(path);
            path.resize(keep);
            skip_space();
            if (peek() == ',') ++i_;
            skip_space();
        }
        ++i_;
    }

    void array(std::string& path) {
        ++i_;
        skip_space();
        for (std::size_t index = 0; i_ < s_.size() && peek() != ']'; ++index) {
            const std::size_t keep = path.size();
            append_segment(path, std::to_string(index));
            value(path);
            path.resize(keep);
            skip_space();
            if (peek() == ',') ++i_;
            skip_space();
        }
        ++i_;
    }

    void scalar(const std::string& path) {
        Scalar sc{path, i_, 0, Kind::Text, false, false};
        const char c = peek();
        if (c == '"') {
            i_ = string_end(i_);
        } else if (s_.substr(i_).starts_with("true") || s_.substr(i_).starts_with("false")) {
            sc.kind = Kind::Bool;
            i_ += c == 't' ? 4 : 5;
        } else if (s_.substr(i_).starts_with("null")) {
            sc.null = true;
            i_ += 4;
        } else {
            sc.kind = Kind::Int;
            while (i_ < s_.size() && std::string_view("+-0123456789.eE").find(s_[i_]) != std::string_view::npos) {
                if (s_[i_] == '.' || s_[i_] == 'e' || s_[i_] == 'E') sc.kind = Kind::Real;
                ++i_;
            }
        }
        sc.length = i_ - sc.offset;
        out_.push_back(std::move(sc));
    }

    std::string_view    s_;
    std::size_t         i_{};
    std::vector<Scalar> out_;
};

Result<std::vector<Scalar>> scalars(std::string_view body, std::string_view file_name) {
    if (Status text = check_file_text(body, file_name); !text.ok()) {
        return Result<std::vector<Scalar>>(std::vector<Diagnostic>(text.diagnostics().begin(), text.diagnostics().end()));
    }
    return Walker(body).run();
}

// "weapon_properties/assault/heat_per_shot" -> "Weapon properties > assault > Heat per shot"; array indices count from 1.
std::string path_in_words(std::string_view path) {
    std::string out;
    std::size_t start = 0;
    while (start <= path.size()) {
        const std::size_t      end = path.find('/', start);
        const std::string_view segment = path.substr(start, end == std::string_view::npos ? std::string_view::npos : end - start);
        if (!out.empty()) out += " > ";
        std::size_t index = 0;
        const auto [p, ec] = std::from_chars(segment.data(), segment.data() + segment.size(), index);
        if (!segment.empty() && ec == std::errc{} && p == segment.data() + segment.size()) {
            out += "item " + std::to_string(index + 1);
        } else {
            std::string words(segment);
            for (char& c : words) {
                if (c == '_') c = ' ';
            }
            if (!words.empty() && words.front() >= 'a' && words.front() <= 'z') words.front() = static_cast<char>(words.front() - 'a' + 'A');
            out += words;
        }
        if (end == std::string_view::npos) break;
        start = end + 1;
    }
    return out;
}

std::optional<model::rules::File> rules_file(std::string_view file_name) {
    if (file_name == model::rules::kArenaRulesName) return model::rules::File::ArenaRules;
    if (file_name.ends_with("_map_settings")) return model::rules::File::MapSettings;
    return std::nullopt;
}

const model::rules::Field* rules_field(std::string_view file_name, std::string_view path) {
    const std::optional<model::rules::File> file = rules_file(file_name);
    if (!file) return nullptr;
    std::string key(path);
    std::ranges::replace(key, '/', '|');
    return model::rules::field_for(*file, key);
}

Kind kind_of(model::rules::Kind k) {
    switch (k) {
        case model::rules::Kind::Int: return Kind::Int;
        case model::rules::Kind::Real: return Kind::Real;
        case model::rules::Kind::Bool: return Kind::Bool;
    }
    return Kind::Real;
}

bool is_number(Kind k) { return k == Kind::Int || k == Kind::Real; }

using StockKinds = std::unordered_map<std::string, Kind>;

// The number kinds of the game's copy, so an edit spelled 300 never turns a Real field into an Int one.
StockKinds stock_number_kinds(std::string_view stock_body) {
    StockKinds kinds;
    if (stock_body.empty() || !check_json(stock_body).ok) return kinds;
    for (Scalar& sc : Walker(stock_body).run()) {
        if (is_number(sc.kind)) kinds.emplace(std::move(sc.path), sc.kind);
    }
    return kinds;
}

// A number's kind is declared (field table, model::rules), else the stock spelling's, else its own spelling's. A
// declared kind of another JSON category (a bool row over a number) leaves the value's own kind.
Kind row_kind(const Scalar& sc, std::optional<Kind> declared, const StockKinds& stock) {
    if (is_number(sc.kind)) {
        if (declared && is_number(*declared)) return *declared;
        if (const auto it = stock.find(sc.path); it != stock.end()) return it->second;
        return sc.kind;
    }
    if (sc.kind == Kind::Text && declared == Kind::Symbol) return Kind::Symbol;
    return sc.kind;
}

FieldRow row_of(std::string_view body, std::string_view file_name, const Scalar& sc, const StockKinds& stock) {
    FieldRow row;
    row.path = sc.path;
    row.value = std::string(body.substr(sc.offset, sc.length));
    if (sc.kind == Kind::Text && row.value.size() >= 2) row.value = row.value.substr(1, row.value.size() - 2);
    if (const detail::SchemaRow* schema = detail::schema_row(file_name, sc.path)) {
        row.label = schema->label;
        row.unit = schema->unit;
        row.tooltip = schema->tooltip;
        row.min = schema->min.value_or(0);
        row.max = schema->max.value_or(0);
        row.min_known = schema->min.has_value();
        row.max_known = schema->max.has_value();
        row.from_schema = true;
        row.kind = row_kind(sc, schema->kind, stock);
    } else if (const model::rules::Field* field = rules_field(file_name, sc.path)) {
        row.label = std::string(field->group) + " > " + std::string(field->label);
        row.tooltip = std::string(field->tooltip);
        row.min = field->min;
        row.max = field->max;
        // model::rules spells "no range" as min == max.
        row.min_known = row.max_known = field->min != field->max;
        row.from_schema = true;
        row.kind = row_kind(sc, kind_of(field->kind), stock);
    } else {
        row.label = path_in_words(sc.path);
        row.kind = row_kind(sc, std::nullopt, stock);
    }
    if (row.kind == Kind::Symbol) std::from_chars(row.value.data(), row.value.data() + row.value.size(), row.symbol, 16);
    if (sc.null) {
        row.read_only = true;
        row.note = "The file holds null here; change it in the Text view.";
    } else if (sc.duplicate) {
        row.read_only = true;
        row.note = "The file repeats this key, and the game reads only one of them; fix it in the Text view.";
    }
    return row;
}

Result<std::string> json_set(std::string_view body, std::string_view path, std::string_view literal) {
    Result<std::vector<Scalar>> found = scalars(body, "this file");
    if (!found.has_value()) return Result<std::string>(std::vector<Diagnostic>(found.diagnostics().begin(), found.diagnostics().end()));
    for (const Scalar& sc : found.value()) {
        if (sc.path != path) continue;
        std::string out;
        out.reserve(body.size() + literal.size());
        out.append(body.substr(0, sc.offset)).append(literal).append(body.substr(sc.offset + sc.length));
        if (detail::files_mutant("span-rewrite")) return pretty_json(out);
        return out;
    }
    return Result<std::string>({blocking("FILE.FIELD.UNKNOWN", "The file has no value at " + std::string(path) + ".")});
}

Result<std::vector<FieldRow>> json_adapter_rows(std::span<const u8> bytes, std::string_view file_name) {
    return json_rows(std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size()), file_name);
}

bool claims_json(u64 type) { return type == json_resource_type(); }

const FormatRegistration kJson{FormatAdapter{
    .id = "json",
    .title = "JSON settings file",
    .access = Access::Editable,
    .claims = claims_json,
    .rows = json_adapter_rows,
    .set = json_set,
}};

// Doubles hold every whole number up to 2^53 exactly.
constexpr double kExactWhole = 9007199254740992.0;

// A whole number as digits: exact from the typed text when it is an integer literal, else from its value.
std::optional<std::string> whole_text(std::string_view typed, double number) {
    long long exact = 0;
    const auto [end, ec] = std::from_chars(typed.data(), typed.data() + typed.size(), exact);
    if (ec != std::errc{} || end != typed.data() + typed.size()) {
        if (std::fabs(number) > kExactWhole) return std::nullopt;
        exact = static_cast<long long>(number);
    }
    char text[24];
    const std::to_chars_result written = std::to_chars(text, text + sizeof text, exact);
    return std::string(text, written.ptr);
}

std::string real_text(double number) {
    std::string text = number_text(number);
    if (text.find_first_of(".eE") == std::string::npos) text += ".0";
    return text;
}

}  // namespace

std::string number_text(double v) {
    char text[32];
    const auto [end, ec] = std::to_chars(text, text + sizeof text, v);
    return ec == std::errc{} ? std::string(text, end) : std::string("?");
}

std::string range_text(const FieldRow& row) {
    const std::string unit = row.unit.empty() ? "" : " " + row.unit;
    if (row.min_known && row.max_known) return "from " + number_text(row.min) + " to " + number_text(row.max) + unit;
    if (row.min_known) return "at least " + number_text(row.min) + unit;
    if (row.max_known) return "at most " + number_text(row.max) + unit;
    return {};
}

Result<std::vector<FieldRow>> json_rows(std::string_view body, std::string_view file_name, std::string_view stock_body) {
    Result<std::vector<Scalar>> found = scalars(body, file_name);
    if (!found.has_value()) return Result<std::vector<FieldRow>>(std::vector<Diagnostic>(found.diagnostics().begin(), found.diagnostics().end()));
    const StockKinds      stock = stock_number_kinds(stock_body);
    std::vector<FieldRow> rows;
    rows.reserve(found.value().size());
    for (const Scalar& sc : found.value()) rows.push_back(row_of(body, file_name, sc, stock));
    return rows;
}

Result<std::string> set_field(std::string_view body, std::string_view file_name, std::string_view path, std::string_view value,
                              std::string_view stock_body) {
    const std::string subject(file_name);
    auto refuse = [&](std::string code, std::string message) { return Result<std::string>({blocking(std::move(code), std::move(message), subject)}); };
    Result<std::vector<FieldRow>> rows = json_rows(body, file_name, stock_body);
    if (!rows.has_value()) return Result<std::string>(std::vector<Diagnostic>(rows.diagnostics().begin(), rows.diagnostics().end()));
    const auto row = std::ranges::find(rows.value(), path, &FieldRow::path);
    if (row == rows.value().end()) return refuse("FILE.FIELD.UNKNOWN", "'" + subject + "' has no value at " + std::string(path) + ".");
    if (row->read_only) return refuse("FILE.FIELD.READ_ONLY", row->label + ": " + row->note);

    std::string literal;
    switch (row->kind) {
        case Kind::Bool:
            if (value != "true" && value != "false") return refuse("FILE.FIELD.KIND", row->label + " is true or false, not '" + std::string(value) + "'.");
            literal = value;
            break;
        case Kind::Int:
        case Kind::Real: {
            double number = 0;
            const auto [end, ec] = std::from_chars(value.data(), value.data() + value.size(), number);
            const bool parsed = ec == std::errc{} && end == value.data() + value.size() && std::isfinite(number) && check_json(value).ok;
            if (!parsed) return refuse("FILE.FIELD.KIND", row->label + " is a number, not '" + std::string(value) + "'.");
            if (row->kind == Kind::Int && number != std::trunc(number)) {
                return refuse("FILE.FIELD.KIND", row->label + " is a whole number, not '" + std::string(value) + "'.");
            }
            const model::rules::Field* rules = rules_field(file_name, path);
            const bool untimed = rules != nullptr && rules->untimed != 0 && number == rules->untimed;
            const bool outside = (row->min_known && number < row->min) || (row->max_known && number > row->max);
            if (outside && !untimed) {
                return refuse("FILE.FIELD.RANGE", row->label + " is " + range_text(*row) + "; " + std::string(value) + " is outside it.");
            }
            if (row->kind == Kind::Real) {
                literal = real_text(number);
                break;
            }
            const std::optional<std::string> whole = whole_text(value, number);
            if (!whole) {
                return refuse("FILE.FIELD.KIND", row->label + " is a whole number; type '" + std::string(value) + "' as digits, without a point or exponent.");
            }
            literal = *whole;
            break;
        }
        case Kind::Text:
        case Kind::Symbol:
            literal = "\"" + std::string(value) + "\"";
            if (!check_json(literal).ok) {
                return refuse("FILE.FIELD.KIND", row->label + " is text; a quote, backslash or line break in it is written with JSON's backslash escapes.");
            }
            break;
    }
    return json_set(body, path, literal);
}

}  // namespace echo::ui::files
