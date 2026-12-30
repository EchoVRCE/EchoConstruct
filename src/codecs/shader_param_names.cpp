#include <echo/codecs/shader_param_names.hpp>
#include <echo/foundation/primitives.hpp>
#include <echo/foundation/work_counters.hpp>

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cmath>
#include <cstdlib>
#include <fstream>

namespace echo::codecs {
namespace {

std::string lowered(std::string_view text) {
    std::string out(text);
    std::ranges::transform(out, out.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return out;
}

Diagnostic rule_refusal(std::string message, const std::filesystem::path& tsv) {
    return {Severity::Blocking, "MAT.EMISSIVE_RULE", std::move(message), echo::generic_path_utf8(tsv), {}};
}

bool is_tint(const ShaderParam& p) { return p.emissive && p.count >= 3; }

}  // namespace

Result<EmissiveRule> load_emissive_rule(const std::filesystem::path& tsv) {
    std::ifstream in(tsv);
    const std::string file = echo::generic_path_utf8(tsv);
    if (!in) return std::vector<Diagnostic>{rule_refusal("The emissive parameter rule " + file + " can't be read.", tsv)};
    EmissiveRule rule;
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line.front() == '#') continue;
        const std::size_t tab = line.find('\t');
        const std::string key = line.substr(0, tab);
        const std::size_t value_end = tab == std::string::npos ? tab : line.find('\t', tab + 1);
        const std::string value = tab == std::string::npos ? std::string() : line.substr(tab + 1, value_end == std::string::npos ? value_end : value_end - tab - 1);
        if (value.empty()) return std::vector<Diagnostic>{rule_refusal("The row '" + line + "' in " + file + " has no value.", tsv)};
        if (key == "word") {
            rule.words.push_back(lowered(value));
        } else if (key == "flash_fallback") {
            rule.flash_fallback.push_back(value);
        } else if (key == "flash_first") {
            rule.flash_first.push_back(value);
        } else {
            return std::vector<Diagnostic>{rule_refusal("The row '" + key + "' in " + file + " is not word, flash_fallback or flash_first.", tsv)};
        }
    }
    if (rule.words.empty()) return std::vector<Diagnostic>{rule_refusal("The emissive parameter rule " + file + " names no word.", tsv)};
    if (rule.flash_fallback.empty()) return std::vector<Diagnostic>{rule_refusal(file + " has no flash_fallback row.", tsv)};
    const std::filesystem::path lit_tsv = tsv.parent_path() / "emissive_lit.tsv";
    std::ifstream lit(lit_tsv);
    bool lit_read = false;
    while (lit && std::getline(lit, line)) {
        if (line.rfind("lit_above\t", 0) != 0) continue;
        char* end = nullptr;
        const char* number = line.c_str() + 10;
        rule.lit_above = std::strtof(number, &end);
        lit_read = end != number && std::isfinite(rule.lit_above) && rule.lit_above >= 0.f;
        break;
    }
    if (!lit_read) {
        return std::vector<Diagnostic>{rule_refusal("The glow level " + echo::generic_path_utf8(lit_tsv) + " has no lit_above row with a number of 0 or more.", lit_tsv)};
    }
    return rule;
}

bool glows_now(const EmissiveRule& rule, Vec3 emission) { return std::max({emission.x, emission.y, emission.z}) > rule.lit_above; }

bool is_emissive(const EmissiveRule& rule, std::string_view parameter_name) {
    const std::string name = lowered(parameter_name);
    return std::ranges::any_of(rule.words, [&](const std::string& word) { return name.find(word) != std::string::npos; });
}

std::vector<ShaderParam> named_shader_params(std::span<const PropertyInfo> properties, const EmissiveRule& rule, const ParamNameOf& name_of) {
    std::vector<ShaderParam> out;
    for (const PropertyInfo& p : properties) {
        if (p.control == PropertyControl::ReadOnly || (p.count != 1 && p.count != 3 && p.count != 4)) continue;
        const std::string_view name = name_of(static_cast<u64>(p.name));
        if (name.empty()) continue;
        out.push_back({std::string(name), p.name, p.count, p.value, is_emissive(rule, name)});
    }
    return out;
}

std::vector<Symbol64> flash_parameters(std::span<const ShaderParam> params, const MaterialEmissionTerms& emission, const EmissiveRule& rule) {
    if (!perf::mutant("flash_first_off")) {
        for (const std::string& name : rule.flash_first) {
            const auto p = std::ranges::find_if(params, [&](const ShaderParam& q) { return q.name == name && q.count >= 3; });
            if (p != params.end()) return {p->symbol};
        }
    }
    std::vector<Symbol64> out;
    const bool lit = glows_now(rule, emission.total);
    for (const EmissionTerm& t : emission.terms) {
        const Symbol64 symbol{t.tint_parameter};
        const bool listed = std::ranges::any_of(params, [&](const ShaderParam& p) { return p.symbol == symbol && is_tint(p); });
        if (listed && glows_now(rule, lit ? t.term : t.at_unit_intensity) && std::ranges::find(out, symbol) == out.end()) out.push_back(symbol);
    }
    if (!out.empty()) return out;
    for (const std::string& name : rule.flash_fallback) {
        const auto p = std::ranges::find_if(params, [&](const ShaderParam& q) { return q.name == name && is_tint(q); });
        if (p != params.end()) return {p->symbol};
    }
    return out;
}

}  // namespace echo::codecs
