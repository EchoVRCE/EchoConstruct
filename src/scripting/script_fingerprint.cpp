#include <echo/scripting/script_fingerprint.hpp>

#include <echo/foundation/hex_key.hpp>
#include <echo/scripting/build.hpp>
#include <echo/scripting/stock_lift.hpp>

#include <algorithm>
#include <charconv>
#include <cstring>
#include <fstream>
#include <iterator>
#include <set>
#include <utility>

namespace echo::script {
namespace {

constexpr std::string_view kBuildLine = "build\t";
constexpr std::string_view kColumns = "asset\tstock_dll\tcpp\tverdict";
constexpr std::pair<LiftOutcome, std::string_view> kOutcomes[] = {
    {LiftOutcome::Equivalent, "equivalent"}, {LiftOutcome::Differs, "differs"}, {LiftOutcome::Refused, "refused"}};

std::string sha256_of(std::string_view text) {
    return container_sha256(std::span(reinterpret_cast<const u8*>(text.data()), text.size()));
}

bool is_sha256(std::string_view s) {
    return s.size() == 64 && s.find_first_not_of("0123456789abcdef") == std::string_view::npos;
}

std::string_view take_until(std::string_view& rest, char separator) {
    const std::size_t at = rest.find(separator);
    const std::string_view head = rest.substr(0, at);
    rest = at == std::string_view::npos ? std::string_view{} : rest.substr(at + 1);
    return head;
}

std::optional<LiftVerdict> parse_row(std::string_view line) {
    LiftVerdict v;
    const std::string_view asset = take_until(line, '\t');
    const auto [end, error] = std::from_chars(asset.data(), asset.data() + asset.size(), v.asset, 16);
    v.stock_dll = take_until(line, '\t');
    v.cpp = take_until(line, '\t');
    const auto outcome = std::find_if(std::begin(kOutcomes), std::end(kOutcomes), [&](const auto& o) { return o.second == line; });
    if (asset.size() != 16 || error != std::errc{} || end != asset.data() + asset.size() || !is_sha256(v.stock_dll) ||
        !is_sha256(v.cpp) || outcome == std::end(kOutcomes)) {
        return std::nullopt;
    }
    v.outcome = outcome->first;
    return v;
}

}  // namespace

std::string stock_dll_sha256(std::span<const u8> container) {
    // The layout is in script_module.hpp: a 16-byte package id, then the DLL behind its u32 size.
    constexpr std::size_t kSizeAt = 16, kDllAt = 20;
    if (container.size() < kDllAt) return {};
    u32 size = 0;
    std::memcpy(&size, container.data() + kSizeAt, sizeof size);
    if (size == 0 || size > container.size() - kDllAt) return {};
    return container_sha256(container.subspan(kDllAt, size));
}

std::string generated_cpp_sha256(std::string_view cpp) { return sha256_of(cpp); }

std::string script_build_basis() {
    return sha256_of("msvc-" + std::string(kScriptToolsetVersion) + "\nrevision-" + std::to_string(kScriptBuildRevision) + "\n" +
                     script_build_recipe());
}

LiftVerdicts LiftVerdicts::parse(std::string_view text, std::string_view build_basis, std::string* problem) {
    LiftVerdicts out;
    const auto report = [&](std::string what) {
        if (problem != nullptr) *problem = std::move(what);
    };
    std::string_view basis;
    std::set<u64> repeated;
    std::size_t malformed = 0;
    while (!text.empty()) {
        std::string_view line = take_until(text, '\n');
        if (line.ends_with('\r')) line.remove_suffix(1);
        if (line.empty() || line.front() == '#' || line == kColumns) continue;
        if (line.starts_with(kBuildLine)) {
            basis = line.substr(kBuildLine.size());
            continue;
        }
        std::optional<LiftVerdict> row = parse_row(line);
        if (!row) {
            ++malformed;
            continue;
        }
        const u64 asset = row->asset;
        if (!out.rows_.emplace(asset, std::move(*row)).second) repeated.insert(asset);
    }
    if (basis != build_basis || !is_sha256(basis)) {
        report("it was made for another version of the script build, so none of it is used");
        return {};
    }
    for (const u64 asset : repeated) out.rows_.erase(asset);
    if (malformed + repeated.size() > 0) {
        report(std::to_string(malformed) + " unreadable rows and " + std::to_string(repeated.size()) + " scripts listed twice are left out");
    }
    return out;
}

LiftVerdicts LiftVerdicts::load(const std::filesystem::path& file, std::string* problem) {
    std::ifstream in(file, std::ios::binary);
    if (!in) {
        if (problem != nullptr) *problem = "it is missing or cannot be read";
        return {};
    }
    const std::string text{std::istreambuf_iterator<char>(in), {}};
    return parse(text, script_build_basis(), problem);
}

const LiftVerdict* LiftVerdicts::row(u64 asset) const {
    const auto at = rows_.find(asset);
    return at == rows_.end() ? nullptr : &at->second;
}

std::optional<LiftOutcome> LiftVerdicts::find(u64 asset, std::string_view stock_dll, std::string_view cpp) const {
    const LiftVerdict* const v = row(asset);
    if (v == nullptr || v->stock_dll != stock_dll || v->cpp != cpp) return std::nullopt;
    return v->outcome;
}

void write_lift_verdicts(std::ostream& out, std::vector<LiftVerdict> verdicts, std::string_view build_basis, std::string_view judged_by) {
    std::sort(verdicts.begin(), verdicts.end(), [](const LiftVerdict& a, const LiftVerdict& b) { return a.asset < b.asset; });
    out <<"# Generated by tools/scripts/census_cycle.py --write-census. Do not edit by hand: a row is written only when its script was judged.\n"
           "# A script the lifter refuses has no row. Reasons are in lift_census.tsv.\n"
           "# judged by " << judged_by << '\n'
        << kBuildLine << build_basis << '\n' << kColumns << '\n';
    for (const LiftVerdict& v : verdicts) {
        const auto outcome = std::find_if(std::begin(kOutcomes), std::end(kOutcomes), [&](const auto& o) { return o.first == v.outcome; });
        out << foundation::HexKey(v.asset) << '\t' << v.stock_dll << '\t' << v.cpp << '\t' << outcome->second << '\n';
    }
}

}  // namespace echo::script
