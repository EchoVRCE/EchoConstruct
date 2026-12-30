#include <echo/scripting/node_docs.hpp>

#include <algorithm>
#include <cctype>
#include <charconv>
#include <fstream>
#include <optional>
#include <set>

namespace echo::script {
namespace {

namespace fs = std::filesystem;

bool is_upper(char c) { return c >= 'A' && c <= 'Z'; }
bool is_lower(char c) { return c >= 'a' && c <= 'z'; }
bool is_digit(char c) { return c >= '0' && c <= '9'; }

std::vector<std::string> split(std::string_view text, char sep) {
    std::vector<std::string> out;
    for (std::size_t at = 0; at <= text.size();) {
        const std::size_t end = std::min(text.find(sep, at), text.size());
        out.emplace_back(text.substr(at, end - at));
        at = end + 1;
    }
    return out;
}

std::string trim(std::string_view s) {
    while (!s.empty() && s.front() == ' ') s.remove_prefix(1);
    while (!s.empty() && s.back() == ' ') s.remove_suffix(1);
    return std::string(s);
}

// A header row naming columns, then data rows; `#` comments and blank lines skipped.
struct Table {
    std::vector<std::string>              header;
    std::vector<std::vector<std::string>> rows;
    std::size_t column(std::string_view name) const {
        return static_cast<std::size_t>(std::find(header.begin(), header.end(), name) - header.begin());
    }
    static std::string_view cell(const std::vector<std::string>& row, std::size_t col) {
        return col < row.size() ? std::string_view(row[col]) : std::string_view();
    }
};

Table read_table(const fs::path& path) {
    Table t;
    std::ifstream in(path);
    for (std::string line; std::getline(in, line);) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line[0] == '#') continue;
        (t.header.empty() ? t.header : t.rows.emplace_back()) = split(line, '\t');
    }
    return t;
}

bool word_matches(std::string_view want, std::span<const std::string> words) {
    const bool prefix = !want.empty() && want.back() == '*';
    if (prefix) want.remove_suffix(1);
    return std::ranges::any_of(words, [&](const std::string& w) { return prefix ? w.starts_with(want) : w == want; });
}

std::optional<u64> parse_asset(std::string_view hex) {
    u64 v{};
    const auto [end, ec] = std::from_chars(hex.data(), hex.data() + hex.size(), v, 16);
    if (ec != std::errc{} || end != hex.data() + hex.size() || hex.empty()) return std::nullopt;
    return v;
}

// Empty when the row has no such column.
std::string_view field(std::string_view row, std::size_t column) {
    for (; column > 0; --column) {
        const std::size_t tab = row.find('\t');
        if (tab == std::string_view::npos) return {};
        row.remove_prefix(tab + 1);
    }
    return row.substr(0, row.find('\t'));
}

std::string read_file(const fs::path& path) {
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    if (!in) return {};
    std::string text(static_cast<std::size_t>(in.tellg()), '\0');
    in.seekg(0);
    in.read(text.data(), static_cast<std::streamsize>(text.size()));
    text.resize(static_cast<std::size_t>(in.gcount()));
    return text;
}

// Up to kMaxExamples stock scripts per class (node_classes.tsv names classes upper case), the scripts named in
// stock_script_roles.tsv (the gamemode rules) first, then file order.
// Only scripts of the census (stock_scripts.tsv): the ones the Scripts panel describes and can open.
std::unordered_map<std::string, std::vector<u64>> read_examples(const fs::path& scripts_dir, const std::set<std::string, std::less<>>& classes) {
    const auto assets = [&](const char* file) {
        std::set<u64> out;
        const Table t = read_table(scripts_dir / file);
        for (const auto& row : t.rows) {
            if (const auto a = parse_asset(Table::cell(row, t.column("asset")))) out.insert(*a);
        }
        return out;
    };
    const std::set<u64> rules_scripts = assets("stock_script_roles.tsv");
    const std::set<u64> census        = assets("stock_scripts.tsv");
    std::unordered_map<std::string, std::vector<u64>> found;
    // 100,000 rows: read whole and cut in place, because a string per cell took seconds on a busy PC.
    const std::string text = read_file(scripts_dir / "node_classes.tsv");
    std::size_t asset_col = 0, class_col = 2;
    bool header = true;
    for (std::string_view rest = text; !rest.empty();) {
        const std::size_t end = std::min(rest.find('\n'), rest.size());
        std::string_view line = rest.substr(0, end);
        rest.remove_prefix(std::min(end + 1, rest.size()));
        if (line.ends_with('\r')) line.remove_suffix(1);
        if (line.empty() || line[0] == '#') continue;
        if (header) {
            header = false;
            const std::vector<std::string> names = split(line, '\t');
            asset_col = static_cast<std::size_t>(std::find(names.begin(), names.end(), "asset") - names.begin());
            class_col = static_cast<std::size_t>(std::find(names.begin(), names.end(), "class") - names.begin());
            continue;
        }
        const std::string_view cls = field(line, class_col);
        if (!classes.contains(cls)) continue;
        const auto asset = parse_asset(field(line, asset_col));
        if (!asset || !census.contains(*asset)) continue;
        std::vector<u64>& list = found[std::string(cls)];
        if (std::ranges::find(list, *asset) == list.end()) list.push_back(*asset);
    }
    for (auto& [cls, list] : found) {
        std::ranges::stable_partition(list, [&](u64 a) { return rules_scripts.contains(a); });
        if (list.size() > kMaxExamples) list.resize(kMaxExamples);
    }
    return found;
}

}  // namespace

bool PinDoc::covers(std::string_view port) const noexcept {
    if (name.ends_with(".*")) return port.size() > name.size() - 1 && port.starts_with(std::string_view(name).substr(0, name.size() - 1));
    return port == name;
}

const PinDoc* NodeDoc::pin(std::string_view port) const noexcept {
    const auto it = std::ranges::find_if(pins, [&](const PinDoc& p) { return p.covers(port); });
    return it != pins.end() ? &*it : nullptr;
}

std::vector<std::string> name_words(std::string_view s) {
    std::vector<std::string> words;
    std::size_t i = 0;
    const auto run = [&](std::size_t j, bool (*pred)(char)) {
        while (j < s.size() && pred(s[j])) ++j;
        return j;
    };
    while (i < s.size()) {
        std::size_t end = i;
        if (is_upper(s[i]) && i + 1 < s.size() && is_lower(s[i + 1])) {
            end = run(run(i + 1, is_lower), is_digit);
        } else if (is_upper(s[i])) {
            end = run(i, is_upper);
            // "IDName": the last capital starts the next word.
            if (end < s.size() && is_lower(s[end]) && end - i > 1) --end;
            else end = run(end, is_digit);
        } else if (is_lower(s[i])) {
            end = run(run(i, is_lower), is_digit);
        } else if (is_digit(s[i])) {
            end = run(i, is_digit);
        } else {
            ++i;
            continue;
        }
        std::string w(s.substr(i, end - i));
        for (char& c : w) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        words.push_back(std::move(w));
        i = end;
    }
    return words;
}

std::string_view rule_category(std::span<const CategoryRule> rules, std::string_view type_name) {
    const std::vector<std::string> words = name_words(type_name);
    for (const CategoryRule& rule : rules) {
        if (std::ranges::any_of(rule.words, [&](const std::string& want) { return word_matches(want, words); })) return rule.category;
    }
    return kOtherCategory;
}

bool exits_unproven(const NodeTypeInfo& e) noexcept {
    return e.role == NodeRole::Bind && !e.is_expression && !e.is_flow;
}

const NodeDoc* NodeDocs::find(std::string_view type) const {
    const auto it = docs_.find(type);
    return it != docs_.end() ? &it->second : nullptr;
}

NodeDocs NodeDocs::load(const fs::path& scripts_dir, const NodeCatalog& catalog, const detail::DocsMutant& mutant) {
    NodeDocs d;
    const fs::path folder = scripts_dir / "node_docs";

    const Table rules = read_table(folder / "categories.tsv");
    for (const auto& row : rules.rows) {
        CategoryRule r{std::string(Table::cell(row, rules.column("rule"))), std::string(Table::cell(row, rules.column("category"))), {}};
        for (const std::string& w : split(Table::cell(row, rules.column("words")), ',')) {
            if (!trim(w).empty()) r.words.push_back(trim(w));
        }
        if (r.name.empty() || r.category.empty() || r.words.empty()) {
            d.problems_.push_back("categories.tsv: a rule needs a name, a category and words: " + r.name);
            continue;
        }
        if (r.name != mutant.drop_rule) d.rules_.push_back(std::move(r));
    }

    std::set<std::string, std::less<>> classes;
    for (const NodeTypeInfo& e : catalog.entries()) {
        NodeDoc doc;
        doc.category  = !e.category.empty() ? e.category : std::string(rule_category(d.rules_, e.name));
        if (exits_unproven(e) && !mutant.drop_exit_sentence) doc.exit_note = kExitSentence;
        if (!e.bind_class.empty()) classes.insert(e.bind_class);
        d.docs_.try_emplace(e.name, std::move(doc));
    }

    const Table written = read_table(folder / "docs.tsv");
    const std::size_t type_col = written.column("type"), category_col = written.column("category"), summary_col = written.column("summary"),
                      use_col = written.column("use"), pins_col = written.column("pins");
    std::set<std::string, std::less<>> seen;
    for (const auto& row : written.rows) {
        const std::string_view type = Table::cell(row, type_col);
        const NodeTypeInfo* e = catalog.find(std::string(type));
        const auto it = d.docs_.find(type);
        if (e == nullptr || it == d.docs_.end()) {
            d.problems_.push_back("docs.tsv: " + std::string(type) + " is not a catalogue type");
            continue;
        }
        if (!seen.insert(std::string(type)).second) {
            d.problems_.push_back("docs.tsv: " + std::string(type) + " has two rows");
            continue;
        }
        NodeDoc& doc = it->second;
        if (const std::string_view category = Table::cell(row, category_col); !category.empty()) doc.category = category;
        doc.summary = Table::cell(row, summary_col);
        doc.use     = Table::cell(row, use_col);
        if (doc.summary.empty()) d.problems_.push_back("docs.tsv: " + std::string(type) + " has no summary");
        for (const std::string& item : split(Table::cell(row, pins_col), ';')) {
            if (trim(item).empty()) continue;
            const std::size_t eq = item.find('=');
            PinDoc pin{trim(std::string_view(item).substr(0, eq)), eq == std::string::npos ? std::string() : trim(std::string_view(item).substr(eq + 1))};
            if (mutant.stale_pin && doc.pins.empty()) pin.name += "_old";
            const bool live = std::ranges::any_of(e->ports, [&](const CatalogPort& p) { return pin.covers(p.name); });
            if (!live || pin.text.empty()) {
                d.problems_.push_back("docs.tsv: " + std::string(type) + " pin \"" + pin.name + "\"" +
                                      (live ? " has no text" : " is not a pin of the type"));
                continue;
            }
            doc.pins.push_back(std::move(pin));
        }
    }

    const auto examples = read_examples(scripts_dir, classes);
    for (const NodeTypeInfo& e : catalog.entries()) {
        if (e.bind_class.empty()) continue;
        if (const auto found = examples.find(e.bind_class); found != examples.end()) d.docs_.find(e.name)->second.examples = found->second;
    }
    return d;
}

}  // namespace echo::script
