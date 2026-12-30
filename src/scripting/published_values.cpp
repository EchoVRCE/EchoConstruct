#include <echo/scripting/published_values.hpp>

#include <algorithm>
#include <charconv>
#include <unordered_set>

namespace echo::script {
namespace {

OwnMutant    g_own_mutant    = OwnMutant::None;
ValuesMutant g_values_mutant = ValuesMutant::None;

std::vector<std::string_view> split(std::string_view s, char sep) {
    std::vector<std::string_view> out;
    for (std::size_t start = 0;;) {
        const std::size_t end = s.find(sep, start);
        out.push_back(s.substr(start, end - start));
        if (end == std::string_view::npos) return out;
        start = end + 1;
    }
}

std::optional<u64> parse_hex(std::string_view s) {
    if (s.starts_with("0x")) s.remove_prefix(2);
    u64 v{};
    const auto [end, ec] = std::from_chars(s.data(), s.data() + s.size(), v, 16);
    if (s.empty() || ec != std::errc{} || end != s.data() + s.size()) return std::nullopt;
    return v;
}

std::string_view trim_cr(std::string_view line) {
    if (line.ends_with('\r')) line.remove_suffix(1);
    return line;
}

std::unordered_set<u64> equivalent_assets(std::string_view census_tsv) {
    std::unordered_set<u64> out;
    for (std::string_view line : split(census_tsv, '\n')) {
        line = trim_cr(line);
        if (line.empty() || line.front() == '#') continue;
        const std::vector<std::string_view> f = split(line, '\t');
        if (f.size() < 2 || f[1] != "equivalent") continue;
        if (const std::optional<u64> asset = parse_hex(f[0])) out.insert(*asset);
    }
    return out;
}

bool known_format(std::string_view f) { return f == "int" || f == "mmss" || f == "seconds" || f == "flag"; }
bool known_family(std::string_view f) { return f == "arena" || f == "combat" || f == "social"; }

}  // namespace

void set_own_mutant_for_test(OwnMutant m) noexcept { g_own_mutant = m; }
void set_values_mutant_for_test(ValuesMutant m) noexcept { g_values_mutant = m; }

bool offered(const PublishedValue& v) noexcept {
    return v.evidence == 'V' || (g_values_mutant == ValuesMutant::OfferEvidenceA && v.evidence == 'A');
}

const PublishedValue* find_value(const std::vector<PublishedValue>& values, std::string_view key) noexcept {
    const auto it = std::ranges::find(values, key, &PublishedValue::key);
    return it == values.end() ? nullptr : &*it;
}

bool valid_own_name(std::string_view name) noexcept {
    if (name.empty() || name.size() > 40 || name.front() < 'a' || name.front() > 'z') return false;
    return std::ranges::all_of(name, [](char c) { return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_'; });
}

u64 own_value_hash(std::string_view name, std::optional<Team> team) {
    std::string hashed = g_own_mutant == OwnMutant::OwnHashPrefix ? "own:" : "";
    hashed += name;
    if (team) hashed += *team == Team::Blue ? "_blue" : "_orange";
    return static_cast<u64>(rad_hash(hashed));
}

u32 format_width(std::string_view format) noexcept {
    if (format == "int" || format == "seconds") return 11;
    if (format == "mmss") return 6;
    if (format == "flag") return 1;
    return 0;
}

Result<std::vector<PublishedValue>> load_published_values(std::string_view tsv, const NodeCatalog& catalog, std::string_view census_tsv) {
    const std::unordered_set<u64> equivalent = equivalent_assets(census_tsv);
    std::vector<PublishedValue> values;
    std::vector<Diagnostic>     refused;
    std::size_t                 line_no = 0;
    for (std::string_view line : split(tsv, '\n')) {
        ++line_no;
        line = trim_cr(line);
        if (line.empty() || line.front() == '#') continue;
        const std::vector<std::string_view> f = split(line, '\t');
        const std::string where = "published_values.tsv line " + std::to_string(line_no);
        auto refuse = [&](std::string code, std::string why) {
            refused.push_back({Severity::Blocking, "GM.VALUES." + code, where + ": " + why + "; the row is not offered.", f.size() > 1 ? std::string(f[1]) : std::string()});
        };
        if (f.size() != 10 || f[0] != "value") {
            refuse("COLUMNS", "a row is 'value' and 9 tab-separated columns, not " + std::to_string(f.size()) + " fields");
            continue;
        }
        PublishedValue v{std::string(f[1]), std::string(f[2]), 0, std::string(f[4]), {}, std::string(f[6]), {}, f[8].size() == 1 ? f[8][0] : '\0', std::string(f[9])};
        const std::optional<u64> hash = parse_hex(f[3]);
        if (v.key.empty() || v.net_name.empty() || v.label.empty()) {
            refuse("COLUMNS", "the key, net name and label are required");
        } else if (find_value(values, v.key) != nullptr) {
            refuse("DUPLICATE", "value " + v.key + " is listed twice");
        } else if (!hash || *hash != static_cast<u64>(rad_hash(v.net_name))) {
            refuse("HASH", "hash " + std::string(f[3]) + " is not the hash of " + v.net_name);
        } else if (catalog.find(v.node_class) == nullptr) {
            refuse("CLASS", "class " + v.node_class + " is not a node in the catalogue");
        } else if (!known_format(v.format)) {
            refuse("FORMAT", "format " + v.format + " is not int, mmss, seconds or flag");
        } else if (v.evidence != 'V' && v.evidence != 'R' && v.evidence != 'A') {
            refuse("EVIDENCE", "evidence " + std::string(f[8]) + " is not V, R or A");
        } else if (v.evidence == 'A' && g_values_mutant != ValuesMutant::OfferEvidenceA) {
            refuse("EVIDENCE", "value " + v.key + " rests on assumption (A); a row is offered on verified evidence only");
        } else {
            v.hash = *hash;
            std::string problem;
            for (std::string_view family : split(f[5], ',')) {
                if (!known_family(family)) problem = "family " + std::string(family) + " is not arena, combat or social";
                v.families.emplace_back(family);
            }
            for (std::string_view writer : split(f[7], ',')) {
                const std::optional<u64> asset = parse_hex(writer);
                if (!asset) {
                    problem = "writer " + std::string(writer) + " is not an asset id";
                } else if (!equivalent.contains(*asset)) {
                    problem = "writer " + std::string(writer) + " is not equivalent in lift_census.tsv, so what it writes is not proven";
                }
                if (asset) v.writers.push_back(*asset);
            }
            if (problem.empty()) {
                values.push_back(std::move(v));
            } else {
                refuse(problem.starts_with("family") ? "FAMILY" : "WRITER", problem);
            }
        }
    }
    Result<std::vector<PublishedValue>> out(std::move(values));
    for (Diagnostic& d : refused) out.add(std::move(d));
    return out;
}

}  // namespace echo::script
