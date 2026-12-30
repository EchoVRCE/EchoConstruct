#include <ui/audio_parts.hpp>
#include <ui/enum_names.hpp>
#include <ui/names.hpp>
#include <ui/object_ref.hpp>
#include <ui/session.hpp>

#include <echo/spec-registry/registry.hpp>

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cstdio>
#include <fstream>
#include <sstream>
#include <unordered_set>

namespace echo::ui {
namespace {

bool g_raw = false;
bool g_raw_id = false;

u64 key_of(std::string_view cls, std::string_view field) {
    u64 h = 0xcbf29ce484222325ull;
    const auto mix = [&](std::string_view s) {
        for (const char ch : s) h = (h ^ static_cast<unsigned char>(ch)) * 0x100000001b3ull;
    };
    mix(cls);
    mix("\t");
    mix(field);
    return h;
}

std::vector<std::string_view> split_tabs(std::string_view line) {
    std::vector<std::string_view> cols;
    for (std::size_t at = 0;;) {
        const std::size_t tab = line.find('\t', at);
        cols.push_back(line.substr(at, tab == std::string_view::npos ? std::string_view::npos : tab - at));
        if (tab == std::string_view::npos) return cols;
        at = tab + 1;
    }
}

// Calls row(line_no, columns) for each line that is not blank, a comment or the header; stops when row returns false.
template <class Row>
void each_row(std::string_view text, Row&& row) {
    std::size_t line_no = 0;
    for (std::size_t at = 0; at < text.size();) {
        const std::size_t end = std::min(text.find('\n', at), text.size());
        std::string_view  line = text.substr(at, end - at);
        at = end + 1;
        ++line_no;
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        if (line.empty() || line.front() == '#') continue;
        const std::vector<std::string_view> cols = split_tabs(line);
        if (cols[0] == "class") continue;
        if (!row(line_no, cols)) return;
    }
}

bool hex_after(std::string_view text, std::string_view prefix) {
    for (std::size_t at = text.find(prefix); at != std::string_view::npos; at = text.find(prefix, at + 1)) {
        const std::size_t digit = at + prefix.size();
        if (digit < text.size() && std::isxdigit(static_cast<unsigned char>(text[digit])) != 0) return true;
    }
    return false;
}

bool cites_engine(std::string_view source) {
    if (source.starts_with("ida ")) {
        const std::size_t name = source.find(" enum ");
        return name != std::string_view::npos && source.find('.', name) != std::string_view::npos;
    }
    if (!source.starts_with("echovr.exe ") && !source.starts_with("libr15.dll ")) return false;
    return hex_after(source, "sub_") || hex_after(source, "0x");
}

}  // namespace

std::optional<EnumNames> EnumNames::parse(std::string_view text, std::string& refusal) {
    EnumNames out;
    bool      refused = false;
    each_row(text, [&](std::size_t line_no, const std::vector<std::string_view>& cols) {
        const std::string where = "line " + std::to_string(line_no);
        refused = true;
        if (cols.size() != 5) {
            refusal = where + " has " + std::to_string(cols.size()) + " columns, not 5 (class, field, value, label, source)";
            return false;
        }
        i64 value = 0;
        const auto [ptr, ec] = std::from_chars(cols[2].data(), cols[2].data() + cols[2].size(), value);
        if (cols[2].empty() || ec != std::errc{} || ptr != cols[2].data() + cols[2].size()) {
            refusal = where + ": value '" + std::string(cols[2]) + "' is not a whole number";
            return false;
        }
        if (cols[0].empty() || cols[1].empty() || cols[3].empty() || cols[4].empty()) {
            refusal = where + " needs a class, a field, a label and a source";
            return false;
        }
        std::vector<EnumValue>& values = out.by_key_[key_of(cols[0], cols[1])];
        if (std::ranges::any_of(values, [&](const EnumValue& v) { return v.value == value; })) {
            refusal = where + " names " + std::string(cols[0]) + "." + std::string(cols[1]) + " " + std::to_string(value) + " twice";
            return false;
        }
        const bool named = cols[3] != kUnnamedRowLabel;
        values.push_back({value, named ? std::string(cols[3]) : std::to_string(value), named});
        ++out.rows_;
        refused = false;
        return true;
    });
    if (refused) return std::nullopt;
    return out;
}

std::vector<std::string> guessed_component_names(std::string_view tsv) {
    std::unordered_set<std::string_view> components;
    for (const registry::CrLayout& layout : registry::cr_layouts()) {
        std::string_view name = layout.type_name;
        if (name.ends_with("Win10")) name.remove_suffix(5);
        components.insert(name);
    }
    std::vector<std::string> guessed;
    each_row(tsv, [&](std::size_t line_no, const std::vector<std::string_view>& cols) {
        if (cols.size() != 5 || !components.contains(cols[0])) return true;
        const std::string_view source = cols[4];
        const char*            why = nullptr;
        if (cols[3] == kUnnamedRowLabel) {
            if (!source.starts_with("stock levels: ")) why = "an unnamed row cites \"stock levels: N\"";
        } else if (source.starts_with("stock levels")) {
            why = "stock levels hold the number, never its name";
        } else if (!cites_engine(source)) {
            why = "its source is not a place in the game's program";
        }
        if (why != nullptr) {
            guessed.push_back("line " + std::to_string(line_no) + ": " + std::string(cols[0]) + "." + std::string(cols[1]) + " " +
                              std::string(cols[2]) + " '" + std::string(cols[3]) + "': " + why);
        }
        return true;
    });
    return guessed;
}

std::span<const EnumValue> EnumNames::values(std::string_view cls, std::string_view field) const {
    if (g_raw) return {};
    const auto it = by_key_.find(key_of(cls, field));
    return it == by_key_.end() ? std::span<const EnumValue>{} : std::span<const EnumValue>(it->second);
}

const EnumNames& enum_names() {
    static const EnumNames table = [] {
        std::ifstream     in(executable_dir() / "data" / "ui" / "enum_names.tsv", std::ios::binary);
        std::stringstream text;
        text << in.rdbuf();
        std::string refusal;
        std::optional<EnumNames> parsed = EnumNames::parse(text.str(), refusal);
        if (!parsed) {
            std::fprintf(stderr, "data/ui/enum_names.tsv: %s; numbers show without names\n", refusal.c_str());
            return EnumNames{};
        }
        return std::move(*parsed);
    }();
    return table;
}

void set_enum_names_raw(bool raw) noexcept { g_raw = raw; }

std::string enum_value_label(std::span<const EnumValue> names, i64 value) {
    for (const EnumValue& v : names) {
        if (v.value == value) return v.label;
    }
    return std::to_string(value) + " (not a stock value)";
}

std::string symbol_value_label(const NameTable* names, u64 value, u64 none, bool sound) {
    if (value == 0 || value == none) return "None";
    if (names == nullptr) return "Unnamed value";
    std::string name = display_symbol(*names, value);
    if (!name.empty() && !name.starts_with("0x")) return name;
    if (sound && value <= 0xFFFFFFFFull) {
        const std::shared_ptr<const SoundEventCatalog> catalog = sound_events();
        if (const SoundEvent* e = catalog->find(static_cast<u32>(value))) return e->label;
    }
    return std::string(kUnnamedValueLabel);
}

std::string object_value_label(u64 nodeid, const ObjectRef* found) {
    if (nodeid == 0) return "None";
    if (found == nullptr) return "Missing object";
    if (g_raw_id) return "Object #" + std::to_string(static_cast<u32>(found->actor));
    return found->label;
}

void set_names_raw_id(bool raw) noexcept { g_raw_id = raw; }

}  // namespace echo::ui
