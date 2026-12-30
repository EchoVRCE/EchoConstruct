#include <echo/document-model/mode_spec.hpp>

#include <echo/foundation/hex_key.hpp>
#include <echo/foundation/work_counters.hpp>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <memory>
#include <optional>
#include <ostream>
#include <set>
#include <variant>

namespace echo::model::mode {

namespace {

bool g_drop_settings = false;
bool g_drop_parts = false;
bool g_drop_own_values = false;
bool g_drop_waived = false;
bool g_refuse_repairs = false;
bool g_all_checked = false;
bool g_ascii_text = false;
std::string g_unhealed;   // test plant: the named load repair keeps the fault as before

constexpr int kFormat = 1;
constexpr int kPartsFormat = 2;   // written only when a field after template_built is set

std::vector<Diagnostic> refusal(std::string code, std::string message);

Diagnostic issue(Severity severity, std::string code, std::string message) {
    return Diagnostic{severity, std::move(code), std::move(message), {}, {}};
}

// The mode.json reader: objects, arrays, strings, numbers and booleans, which is all save_mode writes.
struct Json;
using JsonObject = std::map<std::string, Json, std::less<>>;
using JsonArray = std::vector<Json>;
struct Json {
    std::variant<std::monostate, bool, double, std::string, std::shared_ptr<JsonArray>, std::shared_ptr<JsonObject>> v;
    const JsonObject* object() const { auto* p = std::get_if<std::shared_ptr<JsonObject>>(&v); return p ? p->get() : nullptr; }
    const JsonArray*  array() const { auto* p = std::get_if<std::shared_ptr<JsonArray>>(&v); return p ? p->get() : nullptr; }
    const std::string* string() const { return std::get_if<std::string>(&v); }
    const double*      number() const { return std::get_if<double>(&v); }
};

class Parser {
public:
    explicit Parser(std::string_view text) : s_(text) {}

    bool parse(Json& out) {
        if (!value(out, 0)) return false;
        skip();
        return i_ == s_.size();
    }

private:
    std::string_view s_;
    std::size_t      i_{};

    void skip() { while (i_ < s_.size() && std::isspace(static_cast<unsigned char>(s_[i_]))) ++i_; }
    bool eat(char c) { skip(); if (i_ < s_.size() && s_[i_] == c) { ++i_; return true; } return false; }

    bool string(std::string& out) {
        if (!eat('"')) return false;
        while (i_ < s_.size()) {
            const char c = s_[i_++];
            if (c == '"') return true;
            if (static_cast<unsigned char>(c) < 0x20) return false;
            if (c != '\\') { out += c; continue; }
            if (i_ >= s_.size()) return false;
            switch (const char e = s_[i_++]) {
                case '"': case '\\': case '/': out += e; break;
                case 'n': out += '\n'; break;
                case 't': out += '\t'; break;
                case 'r': out += '\r'; break;
                case 'b': out += '\b'; break;
                case 'f': out += '\f'; break;
                case 'u': {
                    std::optional<u32> code = hex4();
                    if (!code || (*code >= 0xDC00 && *code <= 0xDFFF)) return false;
                    if (*code >= 0xD800 && *code <= 0xDBFF) {
                        if (s_.substr(i_, 2) != "\\u") return false;
                        i_ += 2;
                        const std::optional<u32> low = hex4();
                        if (!low || *low < 0xDC00 || *low > 0xDFFF) return false;
                        code = 0x10000 + ((*code - 0xD800) << 10) + (*low - 0xDC00);
                    }
                    append_utf8(out, *code);
                    break;
                }
                default: return false;
            }
        }
        return false;
    }

    std::optional<u32> hex4() {
        if (i_ + 4 > s_.size()) return std::nullopt;
        u32 code = 0;
        for (const char h : s_.substr(i_, 4)) {
            if (!std::isxdigit(static_cast<unsigned char>(h))) return std::nullopt;
            code = code * 16 + static_cast<u32>(std::isdigit(static_cast<unsigned char>(h)) ? h - '0' : (std::tolower(h) - 'a' + 10));
        }
        i_ += 4;
        return code;
    }

    static void append_utf8(std::string& out, u32 code) {
        if (code < 0x80) {
            out += static_cast<char>(code);
        } else if (code < 0x800) {
            out += static_cast<char>(0xC0 | (code >> 6));
            out += static_cast<char>(0x80 | (code & 0x3F));
        } else if (code < 0x10000) {
            out += static_cast<char>(0xE0 | (code >> 12));
            out += static_cast<char>(0x80 | ((code >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (code & 0x3F));
        } else {
            out += static_cast<char>(0xF0 | (code >> 18));
            out += static_cast<char>(0x80 | ((code >> 12) & 0x3F));
            out += static_cast<char>(0x80 | ((code >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (code & 0x3F));
        }
    }

    bool value(Json& out, int depth) {
        if (depth > 16) return false;
        skip();
        if (i_ >= s_.size()) return false;
        const char c = s_[i_];
        if (c == '"') { std::string str; if (!string(str)) return false; out.v = std::move(str); return true; }
        if (c == '{') {
            ++i_;
            auto object = std::make_shared<JsonObject>();
            if (!eat('}')) {
                do {
                    std::string key;
                    Json        member;
                    if (!string(key) || !eat(':') || !value(member, depth + 1)) return false;
                    if (!object->emplace(std::move(key), std::move(member)).second) return false;
                } while (eat(','));
                if (!eat('}')) return false;
            }
            out.v = std::move(object);
            return true;
        }
        if (c == '[') {
            ++i_;
            auto array = std::make_shared<JsonArray>();
            if (!eat(']')) {
                do {
                    Json element;
                    if (!value(element, depth + 1)) return false;
                    array->push_back(std::move(element));
                } while (eat(','));
                if (!eat(']')) return false;
            }
            out.v = std::move(array);
            return true;
        }
        if (s_.substr(i_, 4) == "true") { i_ += 4; out.v = true; return true; }
        if (s_.substr(i_, 5) == "false") { i_ += 5; out.v = false; return true; }
        const std::string rest(s_.substr(i_, 40));
        char*             end = nullptr;
        const double      number = std::strtod(rest.c_str(), &end);
        if (end == rest.c_str()) return false;
        i_ += static_cast<std::size_t>(end - rest.c_str());
        out.v = number;
        return true;
    }
};

std::string json_escaped(std::string_view text) {
    std::string out;
    for (const char c : text) {
        if (c == '"' || c == '\\') { out += '\\'; out += c; }
        else if (c == '\n') out += "\\n";
        else if (c == '\t') out += "\\t";
        else if (g_ascii_text && static_cast<unsigned char>(c) > 0x7E) out += "\\u003f";
        else if (static_cast<unsigned char>(c) < 0x20 || c == 0x7F) {
            char buffer[8];
            std::snprintf(buffer, sizeof buffer, "\\u%04x", static_cast<unsigned>(c));
            out += buffer;
        } else out += c;
    }
    return out;
}

std::string json_quoted(std::string_view text) { return "\"" + json_escaped(text) + "\""; }

// json_quoted's bytes for a literal that may hold keys. The escaper works one character at a time, so escaping each
// text part alone gives the same bytes, and a key spelling holds nothing that needs escaping.
void write_json_literal(std::ostream& out, const foundation::KeyText& literal) {
    out << '"';
    literal.for_each_part([&](const foundation::KeyText::Part& part) {
        if (part.is_key) out << foundation::HexKey(part.value, part.spec);
        else out << json_escaped(part.text);
    });
    out << '"';
}

std::string number_text(double v) {
    char buffer[32];
    std::snprintf(buffer, sizeof buffer, "%.17g", v);
    return buffer;
}

std::string_view rules_kind_key(rules::Kind k) {
    switch (k) {
        case rules::Kind::Int: return "int";
        case rules::Kind::Bool: return "bool";
        case rules::Kind::Real: break;
    }
    return "real";
}

bool rules_kind_from(std::string_view key, rules::Kind& out) {
    if (key == "int") out = rules::Kind::Int;
    else if (key == "real") out = rules::Kind::Real;
    else if (key == "bool") out = rules::Kind::Bool;
    else return false;
    return true;
}

bool known_family(std::string_view f) { return f == "arena" || f == "combat" || f == "social"; }

bool legal_name(std::string_view s, bool allow_dot) {
    if (s.empty() || s.size() > 63) return false;
    for (const char c : s) {
        const bool ok = std::isalnum(static_cast<unsigned char>(c)) || c == '_' || (allow_dot && c == '.');
        if (!ok) return false;
    }
    return true;
}

bool literal_fits(rules::Kind kind, std::string_view literal, double& number) {
    if (kind == rules::Kind::Bool) {
        number = literal == "true" ? 1.0 : 0.0;
        return literal == "true" || literal == "false";
    }
    const std::optional<double> parsed = rules::parse_literal(literal);
    if (!parsed) return false;
    number = *parsed;
    return kind != rules::Kind::Int || number == static_cast<double>(static_cast<long long>(number));
}

std::string_view kind_noun(rules::Kind kind) {
    return kind == rules::Kind::Int ? "a whole number" : kind == rules::Kind::Bool ? "true or false" : "a number";
}

bool rule_literal_readable(const rules::Field& field, std::string_view literal) {
    return field.kind == rules::Kind::Bool ? literal == "true" || literal == "false" : rules::parse_literal(literal).has_value();
}

const std::string* member_string(const JsonObject& o, std::string_view key) {
    const auto it = o.find(key);
    return it == o.end() ? nullptr : it->second.string();
}

double member_number(const JsonObject& o, std::string_view key) {
    const auto it = o.find(key);
    const double* n = it == o.end() ? nullptr : it->second.number();
    return n ? *n : 0.0;
}

// hex64's form: 0x, then 1 to 16 hex digits and nothing else.
bool parse_hex64(const std::string& text, u64& out) {
    const std::string_view digits = std::string_view(text).substr(text.starts_with("0x") ? 2 : text.size());
    if (digits.empty() || digits.size() > 16 || !std::ranges::all_of(digits, [](char c) { return std::isxdigit(static_cast<unsigned char>(c)) != 0; })) {
        return false;
    }
    out = std::strtoull(digits.data(), nullptr, 16);
    return true;
}

Result<ModeSpec> malformed(std::string what) {
    return refusal("MODE.JSON.MALFORMED", "mode.json: " + what + ".");
}

bool whole_u32(const Json& j, u32& out) {
    const double* n = j.number();
    if (n == nullptr || !(*n >= 0.0 && *n <= 4294967295.0) || *n != static_cast<double>(static_cast<u32>(*n))) return false;
    out = static_cast<u32>(*n);
    return true;
}

bool has_parts_format_fields(const ModeSpec& s) {
    return !s.preset.empty() || !s.parts.empty() || s.next_part_id != 1 || s.team_size != 0 || s.built_body_hash != 0 || !s.own_values.empty() || !s.waived.empty() ||
           s.server_rules;
}

// An own value listed twice with the same class is one value: the repeat is dropped and named in `repaired`. Two
// classes under one name stay refused, since either could be the one the mode graph reads.
std::vector<Diagnostic> read_own_values(const JsonObject& o, ModeSpec& spec, std::vector<std::string>& repaired) {
    const auto it = o.find("own_values");
    if (it == o.end()) return {};
    if (it->second.array() == nullptr) return refusal("MODE.JSON.OWN_VALUE", "mode.json: \"own_values\" is not a list.");
    const JsonArray& rows = *it->second.array();
    for (std::size_t i = 0; i < rows.size(); ++i) {
        const JsonObject* row = rows[i].object();
        const std::string* name = row ? member_string(*row, "name") : nullptr;
        const std::string* node_class = row ? member_string(*row, "class") : nullptr;
        if (name == nullptr || name->empty() || node_class == nullptr || (*node_class != "R15NetInt" && *node_class != "R15NetReal")) {
            return refusal("MODE.JSON.OWN_VALUE", "mode.json own value " + std::to_string(i + 1) + ": needs a name and a class R15NetInt or R15NetReal.");
        }
        if (const auto earlier = std::ranges::find(spec.own_values, *name, &OwnValue::name); earlier != spec.own_values.end()) {
            if (g_refuse_repairs || earlier->node_class != *node_class) {
                return refusal("MODE.JSON.OWN_VALUE", "mode.json own value " + std::to_string(i + 1) + ": '" + *name + "' is listed twice" +
                                                          (earlier->node_class != *node_class ? " with two classes." : "."));
            }
            repaired.push_back("own value " + std::to_string(i + 1) + " ('" + *name + "') repeated an earlier one; the repeat is dropped");
            continue;
        }
        spec.own_values.push_back({*name, *node_class});
    }
    return {};
}

// A waiver only lets a requirement go unchecked, so a broken one is dropped and named in `repaired`: the
// requirement is checked again, which can only add findings.
std::vector<Diagnostic> read_waived(const JsonObject& o, ModeSpec& spec, std::vector<std::string>& repaired) {
    const auto it = o.find("waived");
    if (it == o.end()) return {};
    const bool refuse = g_unhealed == "waiver";
    if (it->second.array() == nullptr) {
        if (refuse) return refusal("MODE.JSON.WAIVED", "mode.json: \"waived\" is not a list.");
        repaired.push_back("held \"waived\" as something other than a list; it is dropped, so every requirement is checked");
        return {};
    }
    const JsonArray& rows = *it->second.array();
    for (std::size_t i = 0; i < rows.size(); ++i) {
        const JsonObject* row = rows[i].object();
        const std::string* requirement = row ? member_string(*row, "requirement") : nullptr;
        const std::string* family = row ? member_string(*row, "family") : nullptr;
        const std::string* evidence = row ? member_string(*row, "evidence") : nullptr;
        const std::string* ingame = row ? member_string(*row, "ingame") : nullptr;
        Waiver w;
        if (requirement && family && evidence && ingame) w = {*requirement, *family, *evidence, *ingame};
        if (!waiver_complete(w)) {
            if (refuse) {
                return refusal("MODE.JSON.WAIVED", "mode.json waiver " + std::to_string(i + 1)
                                                       + ": needs a requirement id, one family, its U<n> claim and its IG<n> check in game.");
            }
            repaired.push_back("waiver " + std::to_string(i + 1) + (requirement ? " ('" + *requirement + "')" : std::string())
                               + " lacked a requirement id, one family, its U<n> claim or its IG<n> check; it is dropped, so that "
                                 "requirement is checked again");
            continue;
        }
        spec.waived.push_back(std::move(w));
    }
    return {};
}

// A part's id only tells parts apart, so a bad one is repaired, never refused: the part keeps its pattern and args
// under a fresh id, and next_part_id moves past every id in use. Each repair is named in `repaired`.
std::vector<Diagnostic> read_parts(const JsonObject& o, ModeSpec& spec, std::vector<std::string>& repaired) {
    bool next_bad = false;
    if (const auto it = o.find("next_part_id"); it != o.end()) {
        if (!whole_u32(it->second, spec.next_part_id) || spec.next_part_id == 0) {
            if (g_refuse_repairs) return refusal("MODE.JSON.PART", "mode.json: \"next_part_id\" must be a whole number from 1 to 4294967295.");
            next_bad = true;
            spec.next_part_id = 1;
        }
    }
    const auto it = o.find("parts");
    if (it == o.end()) {
        if (next_bad) repaired.push_back("had an unreadable next_part_id; it is 1 again");
        return {};
    }
    if (it->second.array() == nullptr) return refusal("MODE.JSON.PART", "mode.json: \"parts\" is not a list.");
    const JsonArray& rows = *it->second.array();
    std::set<u32>    ids;
    std::vector<std::size_t> needs_id;   // indexes into spec.parts
    for (std::size_t i = 0; i < rows.size(); ++i) {
        const auto bad = [i](const std::string& what) {
            return refusal("MODE.JSON.PART", "mode.json part " + std::to_string(i + 1) + ": " + what + ".");
        };
        const JsonObject* row = rows[i].object();
        if (row == nullptr) return bad("not an object");
        ModePart   part;
        const auto id = row->find("id");
        const bool readable_id = id != row->end() && whole_u32(id->second, part.id) && part.id != 0;
        if (g_refuse_repairs) {
            if (!readable_id) return bad("needs a whole-number id from 1");
            if (!next_bad && part.id >= spec.next_part_id) {
                return bad("id " + std::to_string(part.id) + " is not below next_part_id " + std::to_string(spec.next_part_id));
            }
            if (ids.contains(part.id)) return bad("id " + std::to_string(part.id) + " is used by an earlier part");
        }
        const std::string* pattern = member_string(*row, "pattern");
        if (pattern == nullptr || pattern->empty()) return bad("needs a pattern");
        part.pattern = *pattern;
        if (const auto args = row->find("args"); args != row->end()) {
            if (args->second.array() == nullptr) return bad("\"args\" is not a list");
            for (const Json& a : *args->second.array()) {
                const JsonObject*  arg = a.object();
                const std::string* name = arg ? member_string(*arg, "name") : nullptr;
                const std::string* value = arg ? member_string(*arg, "value") : nullptr;
                if (name == nullptr || name->empty() || value == nullptr) return bad("an arg needs a name and a value");
                part.args.push_back({*name, *value});
            }
            // Any writer may append args unsorted; the spec keeps them in name order.
            std::ranges::stable_sort(part.args, {}, &PartArg::name);
            const auto twice = std::ranges::adjacent_find(part.args, {}, &PartArg::name);
            if (twice != part.args.end()) return bad("arg '" + twice->name + "' is given twice");
        }
        if (!readable_id || !ids.insert(part.id).second) {
            repaired.push_back("part " + std::to_string(i + 1) + " ('" + part.pattern + "') " +
                               (readable_id ? "shared id " + std::to_string(part.id) + " with an earlier part" : std::string("had no usable id")) +
                               "; it has a new id");
            needs_id.push_back(spec.parts.size());
            part.id = 0;
        }
        spec.parts.push_back(std::move(part));
    }
    const u32 highest = ids.empty() ? 0 : *ids.rbegin();
    if (next_bad || highest >= spec.next_part_id) {
        if (!next_bad) repaired.push_back("next_part_id " + std::to_string(spec.next_part_id) + " was not above every part id");
        else repaired.push_back("had an unreadable next_part_id");
        if (highest == 0xFFFFFFFFu && !needs_id.empty()) return refusal("MODE.JSON.PART", "mode.json: no part id is left for the repaired parts.");
        spec.next_part_id = highest == 0xFFFFFFFFu ? highest : highest + 1;
    }
    for (const std::size_t at : needs_id) {
        if (spec.next_part_id == 0xFFFFFFFFu) return refusal("MODE.JSON.PART", "mode.json: no part id is left for the repaired parts.");
        spec.parts[at].id = spec.next_part_id++;
    }
    return {};
}

}  // namespace

void plant_drop_settings_for_test(bool on) { g_drop_settings = on; }

std::string_view kind_key(ModeKind k) noexcept {
    switch (k) {
        case ModeKind::Modified: return "modified";
        case ModeKind::Custom: return "custom";
        case ModeKind::Stock: break;
    }
    return "stock";
}

std::string_view kind_label(ModeKind k) noexcept {
    switch (k) {
        case ModeKind::Modified: return "Modified stock mode";
        case ModeKind::Custom: return "Custom mode";
        case ModeKind::Stock: break;
    }
    return "Stock";
}

StoredMode stored_mode_of(std::string_view family) noexcept {
    if (family == "arena") return StoredMode::Arena;
    if (family == "combat") return StoredMode::Combat;
    if (family == "social") return StoredMode::Social;
    return StoredMode::Unset;
}

std::string effective_profile(const ModeSpec& spec) {
    if (!spec.requirements_profile.empty()) return spec.requirements_profile;
    if (spec.family == "combat" && !spec.combat_mode.empty()) return "combat:" + spec.combat_mode;
    return spec.family;
}

namespace {
bool g_drop_template = false;
bool g_no_rules_graph_always_blocking = false;
bool g_one_team_cap = false;
}  // namespace
void plant_drop_template_for_test(bool on) { g_drop_template = on; }
void plant_no_rules_graph_always_blocking_for_test(bool on) { g_no_rules_graph_always_blocking = on; }
void plant_drop_parts_for_test(bool on) { g_drop_parts = on; }
void plant_drop_own_values_for_test(bool on) { g_drop_own_values = on; }
void plant_one_team_cap_for_test(bool on) { g_one_team_cap = on; }
void plant_drop_waived_for_test(bool on) { g_drop_waived = on; }
void plant_refuse_repairs_for_test(bool on) { g_refuse_repairs = on; }
void plant_unhealed_for_test(std::string_view heal) { g_unhealed = heal; }
void plant_treat_all_checked_for_test(bool on) { g_all_checked = on; }

bool waiver_complete(const Waiver& w) noexcept {
    const auto numbered = [](std::string_view id, std::string_view prefix) {
        return id.size() > prefix.size() && id.starts_with(prefix)
            && std::ranges::all_of(id.substr(prefix.size()), [](char c) { return c >= '0' && c <= '9'; });
    };
    return !w.requirement.empty() && !w.family.empty() && w.family != "*" && numbered(w.evidence, "U") && numbered(w.ingame, "IG");
}

std::vector<std::string> waived_rows(const ModeSpec& spec) {
    std::vector<std::string> out;
    for (const Waiver& w : spec.waived) {
        if (w.family == spec.family) out.push_back(w.requirement);
    }
    return out;
}
void plant_ascii_text_for_test(bool on) { g_ascii_text = on; }

ModeKind derived_kind(const ModeSpec& spec) noexcept {
    if (!spec.template_key.empty() || !spec.parts.empty() || spec.rules_graph != 0) return ModeKind::Custom;
    return spec.rules.empty() ? ModeKind::Stock : ModeKind::Modified;
}

void write_mode(std::ostream& out, const ModeSpec& spec) {
    out << "{\n  \"format\": " + std::to_string(has_parts_format_fields(spec) ? kPartsFormat : kFormat) + ",\n";
    out << "  \"name\": " + json_quoted(spec.name) + ",\n";
    out << "  \"kind\": " + json_quoted(kind_key(spec.kind)) + ",\n";
    out << "  \"family\": " + json_quoted(spec.family) + ",\n";
    out << "  \"gametypes\": [";
    for (std::size_t i = 0; i < spec.gametypes.size(); ++i) out << (i ? ", " : "") + json_quoted(spec.gametypes[i]);
    out << "],\n  \"rules\": [";
    bool first = true;
    for (const auto& [key, literal] : spec.rules) {
        out << std::string(first ? "\n" : ",\n") + "    {\"file\": " + json_quoted(rules::file_key(key.first)) + ", \"path\": "
               + json_quoted(key.second) + ", \"value\": " + json_quoted(literal) + "}";
        first = false;
    }
    out << std::string(first ? "" : "\n  ") + "],\n  \"settings\": [";
    first = true;
    for (const ModeSetting& s : spec.settings) {
        out << std::string(first ? "\n" : ",\n") + "    {\"key\": " + json_quoted(s.key) + ", \"label\": " + json_quoted(s.label)
               + ", \"kind\": " + json_quoted(rules_kind_key(s.kind)) + ", \"default\": " + json_quoted(s.default_literal)
               + ", \"value\": " + json_quoted(s.value_literal) + ", \"min\": " + number_text(s.min) + ", \"max\": " + number_text(s.max) + "}";
        first = false;
    }
    out << std::string(first ? "" : "\n  ") + "],\n  \"rules_graph\": \"" << foundation::HexKey(spec.rules_graph, foundation::k0xHex16) << "\",\n";
    out << "  \"combat_mode\": " + json_quoted(spec.combat_mode) + ",\n";
    out << "  \"requirements_profile\": " + json_quoted(spec.requirements_profile);
    if (!spec.template_key.empty() && !g_drop_template) out << ",\n  \"template\": " + json_quoted(spec.template_key);
    if (!spec.template_built.empty()) {
        out << ",\n  \"template_built\": ";
        write_json_literal(out, spec.template_built);
    }
    if (!spec.preset.empty()) out << ",\n  \"preset\": " + json_quoted(spec.preset);
    if (!spec.parts.empty() && !g_drop_parts) {
        out << ",\n  \"parts\": [";
        for (std::size_t i = 0; i < spec.parts.size(); ++i) {
            const ModePart& p = spec.parts[i];
            out << std::string(i ? ",\n" : "\n") + "    {\"id\": " + std::to_string(p.id) + ", \"pattern\": " + json_quoted(p.pattern) + ", \"args\": [";
            for (std::size_t j = 0; j < p.args.size(); ++j) {
                out << std::string(j ? ", " : "") + "{\"name\": " + json_quoted(p.args[j].name) + ", \"value\": ";
                write_json_literal(out, p.args[j].literal);
                out << "}";
            }
            out << "]}";
        }
        out << "\n  ]";
    }
    if (spec.next_part_id != 1) out << ",\n  \"next_part_id\": " + std::to_string(spec.next_part_id);
    if (spec.team_size != 0) out << ",\n  \"team_size\": " + std::to_string(spec.team_size);
    if (spec.server_rules) out << ",\n  \"server_rules\": " << (*spec.server_rules ? "true" : "false");
    if (spec.built_body_hash != 0) out << ",\n  \"built_body_hash\": \"" << foundation::HexKey(spec.built_body_hash, foundation::k0xHex16) << "\"";
    if (!spec.own_values.empty() && !g_drop_own_values) {
        out << ",\n  \"own_values\": [";
        for (std::size_t i = 0; i < spec.own_values.size(); ++i) {
            const OwnValue& v = spec.own_values[i];
            out << std::string(i ? ", " : "") + "{\"name\": " + json_quoted(v.name) + ", \"class\": " + json_quoted(v.node_class) + "}";
        }
        out << "]";
    }
    if (!spec.waived.empty() && !g_drop_waived) {
        out << ",\n  \"waived\": [";
        for (std::size_t i = 0; i < spec.waived.size(); ++i) {
            const Waiver& w = spec.waived[i];
            out << std::string(i ? ", " : "") + "{\"requirement\": " + json_quoted(w.requirement) + ", \"family\": " + json_quoted(w.family)
                   + ", \"evidence\": " + json_quoted(w.evidence) + ", \"ingame\": " + json_quoted(w.ingame) + "}";
        }
        out << "]";
    }
    out << "\n}\n";
}

Result<ModeSpec> load_mode(std::string_view json) {
    Json root;
    if (!Parser(json).parse(root) || root.object() == nullptr) return malformed("not one JSON object");
    const JsonObject& o = *root.object();
    if (const double format = member_number(o, "format"); format != kFormat && format != kPartsFormat) {
        return refusal("MODE.JSON.FORMAT", "mode.json has format " + number_text(format) + "; this editor reads formats 1 and 2.");
    }
    ModeSpec spec;
    if (const std::string* name = member_string(o, "name")) spec.name = *name;
    const std::string* kind = member_string(o, "kind");
    if (kind == nullptr) return malformed("no \"kind\"");
    if (*kind == "stock") spec.kind = ModeKind::Stock;
    else if (*kind == "modified") spec.kind = ModeKind::Modified;
    else if (*kind == "custom") spec.kind = ModeKind::Custom;
    else return refusal("MODE.JSON.KIND", "mode.json kind \"" + *kind + "\" is not stock, modified or custom.");
    const std::string* family = member_string(o, "family");
    if (family == nullptr || !known_family(*family)) return refusal("MODE.JSON.FAMILY", "mode.json family must be arena, combat or social.");
    spec.family = *family;
    std::vector<std::string> repaired;

    if (const auto it = o.find("gametypes"); it != o.end()) {
        if (it->second.array() == nullptr) return malformed("\"gametypes\" is not a list");
        for (const Json& g : *it->second.array()) {
            if (g.string() == nullptr) return malformed("a gametype is not a string");
            if (g_unhealed != "gametype" && std::ranges::find(spec.gametypes, *g.string()) != spec.gametypes.end()) {
                repaired.push_back("listed the gametype '" + *g.string() + "' twice; the repeat is dropped");
                continue;
            }
            spec.gametypes.push_back(*g.string());
        }
    }
    if (const auto it = o.find("rules"); it != o.end()) {
        if (it->second.array() == nullptr) return malformed("\"rules\" is not a list");
        for (const Json& r : *it->second.array()) {
            const JsonObject* row = r.object();
            const std::string* file = row ? member_string(*row, "file") : nullptr;
            const std::string* path = row ? member_string(*row, "path") : nullptr;
            const std::string* value = row ? member_string(*row, "value") : nullptr;
            const std::optional<rules::File> parsed = file ? rules::file_from_key(*file) : std::nullopt;
            if (!parsed || path == nullptr || value == nullptr) return malformed("a rules row needs file, path and value");
            // An override the stock rules cannot take changes nothing in game, so dropping it keeps what the game plays.
            const rules::Field* field = rules::field_for(*parsed, *path);
            if (g_unhealed != "rule" && field == nullptr) {
                repaired.push_back("changed '" + *path + "', which is no setting of the stock rules; the change is dropped");
                continue;
            }
            if (g_unhealed != "rule" && !rule_literal_readable(*field, *value)) {
                repaired.push_back("set " + std::string(field->label) + " to '" + *value + "', which is not " + std::string(kind_noun(field->kind))
                                   + "; the change is dropped, so the stock value applies");
                continue;
            }
            spec.rules[{*parsed, *path}] = *value;
        }
    }
    if (const auto it = o.find("settings"); it != o.end()) {
        if (it->second.array() == nullptr) return malformed("\"settings\" is not a list");
        for (const Json& r : *it->second.array()) {
            const JsonObject* row = r.object();
            const std::string* key = row ? member_string(*row, "key") : nullptr;
            const std::string* kind_text = row ? member_string(*row, "kind") : nullptr;
            ModeSetting setting;
            if (key == nullptr || kind_text == nullptr || !rules_kind_from(*kind_text, setting.kind)) {
                return malformed("a setting needs a key and a kind of int, real or bool");
            }
            setting.key = *key;
            if (const std::string* s = member_string(*row, "label")) setting.label = *s;
            if (const std::string* s = member_string(*row, "default")) setting.default_literal = *s;
            if (const std::string* s = member_string(*row, "value")) setting.value_literal = *s;
            setting.min = member_number(*row, "min");
            setting.max = member_number(*row, "max");
            if (double number = 0; g_unhealed != "setting" && !setting.value_literal.empty() &&
                                   !literal_fits(setting.kind, setting.value_literal, number)) {
                repaired.push_back("gave the setting '" + (setting.label.empty() ? setting.key : setting.label) + "' the value '" +
                                   setting.value_literal + "', which is not " + std::string(kind_noun(setting.kind)) +
                                   "; the value is cleared, so its default applies");
                setting.value_literal.clear();
            }
            spec.settings.push_back(std::move(setting));
        }
    }
    if (const std::string* graph = member_string(o, "rules_graph"); graph && !parse_hex64(*graph, spec.rules_graph)) {
        return malformed("\"rules_graph\" is not a hex number");
    }
    if (const std::string* s = member_string(o, "combat_mode")) spec.combat_mode = *s;
    if (const std::string* s = member_string(o, "requirements_profile")) spec.requirements_profile = *s;
    if (const std::string* s = member_string(o, "template")) spec.template_key = *s;
    if (const std::string* s = member_string(o, "template_built")) spec.template_built = *s;
    if (const std::string* s = member_string(o, "preset")) spec.preset = *s;
    if (const auto it = o.find("team_size"); it != o.end() && !whole_u32(it->second, spec.team_size)) {
        return malformed("\"team_size\" is not a whole number");
    }
    if (const u32 most = kMaxPlayers / kTeamCount; g_unhealed != "team" && spec.team_size > most) {
        repaired.push_back("asked for teams of " + std::to_string(spec.team_size) + ", and a match's " + std::to_string(kMaxPlayers) +
                           " player slots hold two teams of at most " + std::to_string(most) + "; teams are " + std::to_string(most) + " now");
        spec.team_size = most;
    }
    if (const auto it = o.find("server_rules"); it != o.end()) {
        if (const bool* chosen = std::get_if<bool>(&it->second.v)) spec.server_rules = *chosen;
    }
    if (const std::string* hash = member_string(o, "built_body_hash"); hash && !parse_hex64(*hash, spec.built_body_hash)) {
        return malformed("\"built_body_hash\" is not a hex number");
    }
    if (std::vector<Diagnostic> refused = read_parts(o, spec, repaired); !refused.empty()) return refused;
    if (std::vector<Diagnostic> refused = read_own_values(o, spec, repaired); !refused.empty()) return refused;
    if (std::vector<Diagnostic> refused = read_waived(o, spec, repaired); !refused.empty()) return refused;
    Result<ModeSpec> loaded(std::move(spec));
    for (const std::string& what : repaired) {
        loaded.add({Severity::Info, "MODE.JSON.REPAIRED", "mode.json " + what + ". Save writes the repaired file.", "mode.json", {}});
    }
    return loaded;
}

ModeSpec mode_from_preset(std::string_view family, std::string_view gametype, const rules::Edits& edits) {
    ModeSpec spec;
    spec.family = known_family(family) ? std::string(family) : "social";
    spec.kind = edits.empty() ? ModeKind::Stock : ModeKind::Modified;
    spec.rules = edits;
    if (!gametype.empty()) spec.gametypes.emplace_back(gametype);
    return spec;
}

Result<std::vector<std::string>> parse_submode_keys(std::string_view tsv) {
    std::vector<std::string> keys;
    int                      key_col = -1, evidence_col = -1;
    std::size_t              start = 0;
    while (start < tsv.size()) {
        std::size_t end = tsv.find('\n', start);
        if (end == std::string_view::npos) end = tsv.size();
        std::string_view line = tsv.substr(start, end - start);
        start = end + 1;
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        if (line.empty() || line.front() == '#') continue;
        std::vector<std::string_view> cells;
        for (std::size_t from = 0;;) {
            const std::size_t tab = line.find('\t', from);
            cells.push_back(line.substr(from, tab == std::string_view::npos ? std::string_view::npos : tab - from));
            if (tab == std::string_view::npos) break;
            from = tab + 1;
        }
        if (key_col < 0) {
            for (std::size_t i = 0; i < cells.size(); ++i) {
                if (cells[i] == "submode") key_col = static_cast<int>(i);
                if (cells[i] == "evidence") evidence_col = static_cast<int>(i);
            }
            if (key_col < 0 || evidence_col < 0) {
                return refusal("MODE.DATA.SUBMODES", "combat_submodes.tsv has no header with `submode` and `evidence`.");
            }
            continue;
        }
        const auto cell = [&](int col) { return col < static_cast<int>(cells.size()) ? cells[col] : std::string_view(); };
        if (cell(key_col).empty() || cell(evidence_col).empty()) continue;
        keys.emplace_back(cell(key_col));
    }
    if (key_col < 0) return refusal("MODE.DATA.SUBMODES", "combat_submodes.tsv has no header with `submode` and `evidence`.");
    return keys;
}

std::string submode_label(std::string_view key) {
    std::string out(key);
    for (char& c : out) if (c == '_') c = ' ';
    if (!out.empty()) out[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(out[0])));
    return out;
}

std::vector<Diagnostic> validate_mode(const ModeSpec& spec, std::span<const std::string> submodes) {
    std::vector<Diagnostic> out;
    if (spec.kind != ModeKind::Stock && !legal_name(spec.name, false)) {
        out.push_back(issue(Severity::Blocking, "MODE.NAME",
                            "Give the mode a name of letters, digits and _ (at most 63), such as capture_the_disc."));
    }
    std::set<std::string_view> seen_gametypes;
    for (const std::string& g : spec.gametypes) {
        if (!legal_name(g, true)) {
            out.push_back(issue(Severity::Blocking, "MODE.GAMETYPE", "The gametype '" + g + "' may use only A-Z, a-z, 0-9, _ and . (at most 63)."));
        } else if (!seen_gametypes.insert(g).second) {
            out.push_back(issue(Severity::Warning, "MODE.GAMETYPE.REPEATED", "The gametype '" + g + "' is listed twice; the map file lists it once."));
        }
    }
    if (spec.kind == ModeKind::Stock && !spec.rules.empty()) {
        out.push_back(issue(Severity::Warning, "MODE.RULES.STOCK",
                            "This map plays the stock mode, so its " + std::to_string(spec.rules.size())
                                + " rules override(s) are not exported. Choose Modified to keep them."));
    }
    if (spec.kind == ModeKind::Modified) {
        for (const auto& [key, literal] : spec.rules) {
            const rules::Field* field = rules::field_for(key.first, key.second);
            const std::optional<double> number = rules::parse_literal(literal);
            if (field == nullptr) {
                out.push_back(issue(Severity::Blocking, "MODE.RULES.UNKNOWN",
                                    "The rules change '" + key.second + "' names no setting of the stock rules, so the game cannot apply it. "
                                    "Save and reopen the level: opening the mode file drops it."));
            } else if (!rule_literal_readable(*field, literal)) {
                out.push_back(issue(Severity::Blocking, "MODE.RULES.LITERAL",
                                    std::string(field->label) + " is set to '" + literal + "', which is not " + std::string(kind_noun(field->kind)) +
                                        ". Type " + std::string(kind_noun(field->kind)) + " for it in Map settings > Game mode."));
            } else if (number) {
                for (Diagnostic& d : rules::check_value(*field, key.second, *number)) out.push_back(std::move(d));
            }
        }
    }
    if (spec.kind != ModeKind::Custom && !spec.settings.empty()) {
        out.push_back(issue(Severity::Warning, "MODE.SETTING.NOT_CUSTOM",
                            "Mode settings belong to a custom mode's rules graph; this mode does not export them."));
    }
    std::set<std::string_view> seen_keys;
    for (const ModeSetting& s : spec.settings) {
        const std::string label = s.label.empty() ? s.key : s.label;
        if (!legal_name(s.key, false)) {
            out.push_back(issue(Severity::Blocking, "MODE.SETTING.KEY", "The setting '" + label + "' needs a key of letters, digits and _ (at most 63)."));
            continue;
        }
        if (!seen_keys.insert(s.key).second) {
            out.push_back(issue(Severity::Blocking, "MODE.SETTING.DUPLICATE", "Two settings use the key '" + s.key + "'."));
        }
        for (const std::string* literal : {&s.default_literal, &s.value_literal}) {
            if (literal->empty() && literal == &s.value_literal) continue;
            double number = 0;
            if (!literal_fits(s.kind, *literal, number)) {
                out.push_back(issue(Severity::Blocking, "MODE.SETTING.LITERAL",
                                    "The mode setting '" + label + "' has " + (literal == &s.value_literal ? "the value '" : "the default '") + *literal +
                                        "', which is not " + std::string(kind_noun(s.kind)) + ". Type " + std::string(kind_noun(s.kind)) +
                                        " for it in Map settings > Game mode."));
            } else if (s.kind != rules::Kind::Bool && s.min < s.max && (number < s.min || number > s.max)) {
                out.push_back(issue(Severity::Warning, "MODE.SETTING.RANGE",
                                    label + " is " + *literal + "; keep it between " + number_text(s.min) + " and " + number_text(s.max) + "."));
            }
        }
    }
    if (!spec.template_key.empty() && spec.family != "arena" && spec.family != "combat") {
        out.push_back(issue(Severity::Blocking, "MODE.TEMPLATE.FAMILY",
                            "The mode template '" + spec.template_key + "' ends the round through the stock rules script, which is not proven on "
                                + spec.family + " maps. Choose no template, or make the mode on an arena or combat map."));
    }
    if (!spec.combat_mode.empty()) {
        if (spec.family != "combat") {
            out.push_back(issue(Severity::Warning, "MODE.SUBMODE.FAMILY",
                                "The combat mode '" + submode_label(spec.combat_mode) + "' applies only to a combat map; it is not exported."));
        } else if (std::find(submodes.begin(), submodes.end(), spec.combat_mode) == submodes.end()) {
            out.push_back(issue(Severity::Blocking, "MODE.SUBMODE.UNKNOWN",
                                "The combat mode '" + spec.combat_mode + "' is not one the game data shows (combat_submodes.tsv)."));
        }
    }
    std::set<u32> part_ids;
    for (const ModePart& p : spec.parts) {
        if (p.id == 0 || p.id >= spec.next_part_id || !part_ids.insert(p.id).second) {
            out.push_back(issue(Severity::Blocking, "MODE.PART.ID",
                                "The part '" + p.pattern + "' has id " + std::to_string(p.id) + ", which is 0, used twice or not below the next id ("
                                    + std::to_string(spec.next_part_id) + "); remove the part and add it again."));
        }
    }
    const u32 teams_on_slots = g_one_team_cap ? 1 : kTeamCount;
    if (u64{spec.team_size} * teams_on_slots > kMaxPlayers) {
        out.push_back(issue(Severity::Warning, "MODE.TEAM_SIZE",
                            "Two teams of " + std::to_string(spec.team_size) + " do not fit: a match has " + std::to_string(kMaxPlayers) +
                                " player slots, so a team holds at most " + std::to_string(kMaxPlayers / kTeamCount) + "."));
    }
    return out;
}

std::string template_values(const ModeSpec& spec) {
    std::string out;
    for (const ModeSetting& s : spec.settings) out += s.key + "=" + (s.value_literal.empty() ? s.default_literal : s.value_literal) + ";";
    return out;
}

// The literal's own bytes, quoted: only the quote and the backslash are escaped, so no text folds into another.
std::string raw_quoted(std::string_view text) {
    std::string out = "\"";
    for (const char c : text) {
        if (c == '"' || c == '\\') out += '\\';
        out += c;
    }
    return out + '"';
}

namespace {
// raw_quoted's bytes for a literal that may hold keys, part by part (raw_quoted escapes one character at a time).
void append_raw_quoted(foundation::KeyText& out, const foundation::KeyText& literal) {
    out.text("\"");
    literal.for_each_part([&](const foundation::KeyText::Part& part) {
        if (part.is_key) {
            out.key(foundation::HexKey(part.value, part.spec), part.kind);
        } else if (perf::mutant("f6c-stamp-unescaped")) {
            out.text(part.text);
        } else {
            const std::string quoted = raw_quoted(part.text);
            out.text(std::string_view(quoted).substr(1, quoted.size() - 2));
        }
    });
    out.text("\"");
}
}  // namespace

foundation::KeyText mode_values(const ModeSpec& spec) {
    foundation::KeyText out(template_values(spec));
    for (const ModePart& p : spec.parts) {
        out.text("part" + std::to_string(p.id) + "=" + raw_quoted(p.pattern));
        for (const PartArg& a : p.args) {
            out.text("," + a.name + "=");
            append_raw_quoted(out, a.literal);
        }
        out.text(";");
    }
    return out;
}

std::vector<Diagnostic> mode_issues(const ModeSpec& spec, const ModeFacts& facts) {
    std::vector<Diagnostic> out = validate_mode(spec, facts.submodes);
    // Starters augment the stock rules and never switch them off, so a mode without a graph still plays its identity;
    // only settings would be lost, because no graph takes them.
    if (spec.kind == ModeKind::Custom && !facts.has_rules_graph) {
        if (!spec.settings.empty() || g_no_rules_graph_always_blocking) {
            out.push_back(issue(Severity::Warning, "MODE.NO_RULES_GRAPH",
                                "The custom mode '" + spec.name + "' has " + std::to_string(spec.settings.size())
                                    + " setting(s) but no rules graph on the rules actor, so the settings reach no graph. Build the "
                                      "mode graph, or choose a script in Map settings > Game mode."));
        } else {
            const std::string identity = spec.gametypes.empty() ? "the " + spec.family + " public gametype" : "'" + spec.gametypes.front() + "'";
            out.push_back(issue(Severity::Warning, "MODE.NO_RULES_GRAPH",
                                "The stock rules run this map as " + identity + "; add parts or a graph to give '" + spec.name
                                    + "' rules of its own."));
        }
    }
    if (!spec.template_key.empty() && facts.has_rules_graph && !spec.template_built.empty() && spec.template_built != mode_values(spec)) {
        out.push_back(issue(Severity::Warning, "MODE.TEMPLATE.STALE",
                            "The Mode settings changed after the rule graph was built, so the game still plays the values it was built "
                            "with. Build it again in Map settings > Game mode."));
    }
    for (const Waiver& w : spec.waived) {
        if (w.family != spec.family) continue;
        if (g_all_checked || std::ranges::find(facts.ingame_checked, w.ingame) != facts.ingame_checked.end()) continue;
        out.push_back(issue(Severity::Warning, "MODE.WAIVED.UNCHECKED",
                            w.requirement + " is waived on static evidence (" + w.evidence + "); not yet checked in game (" + w.ingame + ")."));
    }
    const std::string profile = effective_profile(spec);
    if (profile == "none" || spec.family != "combat" || spec.combat_mode.empty()) return out;
    const StoredMode family = stored_mode_of(spec.family);
    for (const ModeRowResult& row : facts.rows) {
        if (row.mode != family || row.objective != spec.combat_mode) continue;
        if (row.objective_present || row.have >= row.min) continue;
        out.push_back(issue(row.severity, "MODE.REQ." + row.id,
                            row.sentence + " (" + submode_label(spec.combat_mode) + ": the map has " + std::to_string(row.have)
                                + " of " + std::to_string(row.min) + ")"));
    }
    return out;
}

Result<ModeExport> export_mode(const ModeSpec& spec, std::span<const std::string> submodes, std::string_view family_gametype) {
    Result<ModeExport> out;
    bool blocked = false;
    for (Diagnostic& d : validate_mode(spec, submodes)) {
        blocked = blocked || d.severity == Severity::Blocking;
        out.add(std::move(d));
    }
    if (blocked) return out;
    ModeExport plan;
    std::set<std::string_view> listed;
    for (const std::string& g : spec.gametypes) {
        if (listed.insert(g).second) plan.gametypes.push_back(g);
    }
    if (plan.gametypes.empty()) plan.gametypes.emplace_back(family_gametype);
    if (spec.kind == ModeKind::Modified) plan.rule_edits = spec.rules;
    if (spec.kind == ModeKind::Custom) {
        plan.template_key = spec.template_key;
        std::vector<SettingParam>& values = spec.template_key.empty() ? plan.params : plan.template_args;
        for (const ModeSetting& s : spec.settings) {
            values.push_back({s.key, static_cast<u64>(rad_hash(s.key)), s.kind, s.value_literal.empty() ? s.default_literal : s.value_literal});
            if (g_drop_settings) break;
        }
    }
    if (spec.family == "combat") plan.submode = spec.combat_mode;
    Result<ModeExport> done(std::move(plan));
    for (const Diagnostic& d : out.diagnostics()) done.add(d);
    return done;
}

}  // namespace echo::model::mode

namespace echo::model::mode {
namespace {
std::vector<Diagnostic> refusal(std::string code, std::string message) {
    return {Diagnostic{Severity::Blocking, std::move(code), std::move(message), {}, {}}};
}
}  // namespace

std::vector<SettingParam> setting_params(const ModeSpec& spec) {
    std::vector<SettingParam> out;
    if (!spec.template_key.empty()) return out;   // a template's values go into its graph's nodes (ModeExport::template_args)
    out.reserve(spec.settings.size());
    for (const ModeSetting& s : spec.settings) {
        out.push_back({s.key, static_cast<u64>(rad_hash(s.key)), s.kind, s.value_literal.empty() ? s.default_literal : s.value_literal});
    }
    return out;
}

}  // namespace echo::model::mode
