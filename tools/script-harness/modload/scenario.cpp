#include "scenario.hpp"

#include <echo/scripting/graph.hpp>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>

namespace es = echo::script;
namespace fs = std::filesystem;
using echo::u32;
using echo::u64;

std::string upper(std::string s) {
    for (char& c : s) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    return s;
}

namespace {

std::vector<std::string> words(const std::string& line) {
    std::istringstream in(line);
    std::vector<std::string> out;
    for (std::string w; in >> w;) out.push_back(w);
    return out;
}

bool number(const std::string& text, double& out) {
    char* end = nullptr;
    out = std::strtod(text.c_str(), &end);
    return !text.empty() && end != nullptr && *end == '\0';
}

// `port=value` or `in:port=value` pairs from `first` on.
bool pairs(const std::vector<std::string>& w, std::size_t first, const char* prefix, PortValues& out, std::string& why) {
    const std::size_t skip = std::strlen(prefix);
    for (std::size_t i = first; i < w.size(); ++i) {
        const std::size_t eq = w[i].find('=');
        if (w[i].compare(0, skip, prefix) != 0 || eq == std::string::npos || eq == skip || eq + 1 == w[i].size()) {
            why = "'" + w[i] + "' is not " + prefix + "<port>=<value>";
            return false;
        }
        out.emplace_back(w[i].substr(skip, eq - skip), w[i].substr(eq + 1));
    }
    return true;
}

std::vector<std::vector<std::string>> read_rows(const fs::path& file) {
    std::ifstream in(file, std::ios::binary);
    std::vector<std::vector<std::string>> rows;
    for (std::string line; std::getline(in, line);) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.rfind("##", 0) == 0 || line.empty()) continue;
        std::vector<std::string> cols;
        std::size_t at = 0;
        for (std::size_t tab; (tab = line.find('\t', at)) != std::string::npos; at = tab + 1) cols.push_back(line.substr(at, tab - at));
        cols.push_back(line.substr(at));
        rows.push_back(std::move(cols));
    }
    return rows;
}

}  // namespace

std::optional<u64> parse_symbol_or_number(const std::string& text) {
    if (text.empty()) return std::nullopt;
    char* end = nullptr;
    if (text.rfind("0x", 0) == 0 || text.rfind("0X", 0) == 0) {
        const u64 v = std::strtoull(text.c_str() + 2, &end, 16);
        return *end == '\0' && end != text.c_str() + 2 ? std::optional<u64>(v) : std::nullopt;
    }
    if (text == "true") return 1;
    if (text == "false") return 0;
    if (std::isdigit(static_cast<unsigned char>(text[0])) || text[0] == '-') {
        const long long v = std::strtoll(text.c_str(), &end, 10);
        return *end == '\0' ? std::optional<u64>(static_cast<u64>(v)) : std::nullopt;
    }
    return static_cast<u64>(echo::rad_hash(text));
}

std::optional<Scenario> parse_scenario(const fs::path& file, std::string& why) {
    std::ifstream in(file, std::ios::binary);
    if (!in) {
        why = "cannot read " + file.string();
        return std::nullopt;
    }
    Scenario s;
    s.name = file.stem().string();
    double last_event = 0, last_value = 0;
    int line_no = 0;
    for (std::string line; std::getline(in, line);) {
        ++line_no;
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (const std::size_t hash = line.find('#'); hash != std::string::npos) line.resize(hash);
        const std::vector<std::string> w = words(line);
        if (w.empty()) continue;
        const std::string at = file.filename().string() + ":" + std::to_string(line_no) + ": ";
        const std::string& kind = w[0];
        double a = 0, b = 0;
        std::string err;
        if (kind == "host" && w.size() == 2) {
            const auto flags = parse_symbol_or_number(w[1]);
            if (!flags || w[1].rfind("0x", 0) != 0) { why = at + "host takes <flags_hex>"; return std::nullopt; }
            s.host_flags = static_cast<unsigned>(*flags);
        } else if (kind == "seconds" && w.size() == 2 && number(w[1], a) && a > 0) {
            s.seconds = a;
        } else if (kind == "event" && (w.size() == 3 || (w.size() == 5 && w[3] == "from")) && number(w[1], a)) {
            const auto name = parse_symbol_or_number(w[2]);
            const auto from = w.size() == 5 ? parse_symbol_or_number(w[4]) : std::optional<echo::u64>(~0ull);
            if (!name || !from || a < last_event) {
                why = at + "event rows take <t> <symbol|0xhash> [from <0xnodeid>], in time order";
                return std::nullopt;
            }
            last_event = a;
            s.events.push_back({a, *name, w[2], static_cast<echo::i64>(*from)});
        } else if (kind == "value" && w.size() >= 5 && number(w[1], a)) {
            if (a < last_value) { why = at + "value rows must be in time order"; return std::nullopt; }
            last_value = a;
            ScenarioValue v{a, upper(w[2]), w[3], w[4], {}};
            if (!pairs(w, 5, "in:", v.in, err)) { why = at + err; return std::nullopt; }
            s.values.push_back(std::move(v));
        } else if (kind == "setvar" && w.size() == 5 && w[3] == "string" && number(w[1], a)) {
            const auto name = parse_symbol_or_number(w[2]);
            if (!name || (!s.setvars.empty() && a < s.setvars.back().t)) {
                why = at + "setvar rows take <t> <symbol|0xhash> string <text>, in time order";
                return std::nullopt;
            }
            s.setvars.push_back({a, *name, w[4]});
        } else if ((kind == "expect" || kind == "forbid") && w.size() >= 4 && number(w[1], a) && number(w[2], b) && a <= b) {
            ScenarioCheck c{kind == "forbid", a, b, upper(w[3]), {}, line.substr(0, line.find_last_not_of(" \t") + 1)};
            if (!pairs(w, 4, "", c.ports, err)) { why = at + err; return std::nullopt; }
            if (const auto writes = std::ranges::find(c.ports, std::string("writes"), &PortValues::value_type::first); writes != c.ports.end()) {
                double n{};
                if (c.forbid || !number(writes->second, n) || n < 0 || n != static_cast<int>(n)) {
                    why = at + "writes=<N> takes a whole count on an expect row";
                    return std::nullopt;
                }
                c.writes = static_cast<int>(n);
                c.ports.erase(writes);
            }
            s.checks.push_back(std::move(c));
        } else {
            why = at + "unrecognised row '" + line + "'";
            return std::nullopt;
        }
    }
    if (s.seconds <= 0) {
        why = file.filename().string() + ": no `seconds <float>` row";
        return std::nullopt;
    }
    if (s.checks.empty()) {
        why = file.filename().string() + ": no expect or forbid row, so the scenario could not fail";
        return std::nullopt;
    }
    return s;
}

std::optional<ScenarioCatalog> load_scenario_catalog(const fs::path& dir, std::string& why) {
    ScenarioCatalog c;
    for (const auto& r : read_rows(dir / "SCRIPT_TYPE_CATALOG.tsv")) {
        if (r.size() < 3 || r[1].rfind("0x", 0) != 0) continue;
        const u64 h = std::strtoull(r[1].c_str() + 2, nullptr, 16);
        c.class_of_hash[h] = upper(r[0]);
        c.hash_of_class[upper(r[0])] = h;
    }
    // valtype as the codegen's schema reads it: column 2, only where every DLL agrees (variants == 1).
    for (const auto& r : read_rows(dir / "EXPRESSION_INPUTS.tsv")) {
        if (r.size() < 9 || r[0] == "class" || r[8] != "1") continue;
        c.inputs[upper(r[0])][r[6]] = {std::strtoull(r[1].c_str(), nullptr, 16), std::atoi(r[2].c_str())};
    }
    if (c.class_of_hash.empty() || c.inputs.empty()) {
        why = "the catalogue at " + dir.string() + " has no SCRIPT_TYPE_CATALOG or EXPRESSION_INPUTS rows";
        return std::nullopt;
    }
    return c;
}
