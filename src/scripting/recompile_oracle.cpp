#include <echo/scripting/recompile_oracle.hpp>

#include <echo/foundation/hex_key.hpp>
#include <echo/foundation/id_name.hpp>

#include <echo/scripting/stock_lift.hpp>

#include <algorithm>
#include <charconv>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <span>
#include <vector>

namespace echo::script {
namespace {

constexpr std::string_view kVerdictMagic = "echo-recompile-verdict 1";

std::string script_called(u64 asset) { return foundation::id_name(asset, foundation::IdKind::Script); }

}  // namespace

model::Document level_with_named_actors(const AuthoredGraph& g) {
    model::Document doc;
    for (const GraphNode& n : g.nodes) {
        for (const auto& [port, lit] : n.literals) {
            if (lit.type != PinType::Actor || lit.bits == 0) continue;
            const auto nodeid = static_cast<ActorNameHash>(lit.bits);
            if (model::find_actor_by_nodeid(doc, nodeid) != nullptr) continue;
            model::Actor& a = doc.actors.emplace_back();
            a.id = static_cast<ActorId>(doc.actors.size());
            a.nodeid = nodeid;
        }
    }
    return doc;
}

Result<GeneratedModule> recompile_source(const AuthoredGraph& graph, const NodeCatalog& catalog, u64 asset) {
    const model::Document level = level_with_named_actors(graph);
    return generate(actor_refs_from_nodeids(graph, level), catalog, level, script_called(asset));
}

std::string codegen_refusal_census(const AuthoredGraph& graph, const NodeCatalog& catalog, u64 asset) {
    const model::Document level = level_with_named_actors(graph);
    std::string list;
    const auto add = [&](std::string_view kind, std::string_view text) {
        if (!list.empty()) list += " || ";
        list.append(kind).append(text);
        std::replace(list.end() - static_cast<std::ptrdiff_t>(text.size()), list.end(), '\t', ' ');
        std::replace(list.end() - static_cast<std::ptrdiff_t>(text.size()), list.end(), '\n', ' ');
    };
    const Result<ScriptGraph> lowered = lower(actor_refs_from_nodeids(graph, level), catalog, level, script_called(asset));
    if (!lowered.has_value()) {
        for (const Diagnostic& d : lowered.diagnostics()) add("LOWER ", d.code + ": " + d.message);
        add("UNREACHED ", "codegen (the graph does not lower)");
        return list;
    }
    const CodegenCensus census = codegen_refusals(lowered.value(), catalog.schema());
    for (const Diagnostic& d : census.refusals) add("", d.code + ": " + d.message);
    for (const std::string& stage : census.unreached) add("UNREACHED ", stage);
    return list;
}

std::optional<std::string> oracle_harness_version(const std::filesystem::path& oracle_exe) {
    std::error_code ec;
    const std::uintmax_t size = std::filesystem::file_size(oracle_exe, ec);
    if (ec || size == 0) return std::nullopt;
    std::vector<u8> bytes(static_cast<std::size_t>(size));
    std::ifstream in(oracle_exe, std::ios::binary);
    if (!in.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()))) return std::nullopt;
    std::string digest = container_sha256(bytes);
    if (digest.empty()) return std::nullopt;
    return digest;
}

std::string recompile_key(u64 asset, std::string_view cpp, std::string_view stock_sha256, std::string_view toolset_version,
                          std::string_view harness_version) {
    std::string text = "msvc-" + std::string(toolset_version) + "\nharness-" + std::string(harness_version) + "\nstock-" +
                       std::string(stock_sha256) + "\nasset-";
    for (int byte = 0; byte < 8; ++byte) text += static_cast<char>((asset >> (8 * byte)) & 0xff);
    text += '\n';
    if (detail::g_mutant_key_hashes_shown_name) text += script_called(asset) + '\n';
    text += cpp;
    return container_sha256(std::span(reinterpret_cast<const u8*>(text.data()), text.size()));
}

std::filesystem::path recompile_verdict_file(const std::filesystem::path& dir, std::string_view key) {
    return dir / (std::string(key) + ".verdict");
}

std::optional<RecompileVerdict> read_recompile_verdict(const std::filesystem::path& file) {
    std::ifstream in(file, std::ios::binary);
    std::string magic, asset_line, verdict_line, detail_line;
    if (!std::getline(in, magic) || !std::getline(in, asset_line) || !std::getline(in, verdict_line) ||
        !std::getline(in, detail_line)) {
        return std::nullopt;
    }
    if (magic != kVerdictMagic || !asset_line.starts_with("asset\t") || !detail_line.starts_with("detail\t")) return std::nullopt;
    RecompileVerdict out;
    if (verdict_line == "verdict\tidentical") {
        out.identical = true;
    } else if (verdict_line != "verdict\tdiffers") {
        return std::nullopt;
    }
    char* end = nullptr;
    out.asset = std::strtoull(asset_line.c_str() + 6, &end, 16);
    if (end != asset_line.c_str() + asset_line.size() || asset_line.size() != 6 + 16) return std::nullopt;
    out.detail = detail_line.substr(7);
    if (std::string counts_line; std::getline(in, counts_line)) {
        if (!counts_line.starts_with("counts")) return std::nullopt;
        CompareCounts c;
        const char* at = counts_line.data() + 6;
        const char* const line_end = counts_line.data() + counts_line.size();
        for (std::size_t* field : {&c.nodes, &c.routes, &c.stock_faults}) {
            if (at == line_end || *at != '\t') return std::nullopt;
            const auto [next, ec] = std::from_chars(at + 1, line_end, *field);
            if (ec != std::errc{}) return std::nullopt;
            at = next;
        }
        if (at != line_end) return std::nullopt;
        out.counts = c;
    }
    return out;
}

bool write_recompile_verdict(const std::filesystem::path& file, const RecompileVerdict& v) {
    std::error_code ec;
    std::filesystem::create_directories(file.parent_path(), ec);
    std::string detail = v.detail;
    for (char& c : detail) {
        if (c == '\n' || c == '\r') c = ' ';
    }
    std::filesystem::path temp = file;
    temp += ".tmp";
    {
        std::ofstream out(temp, std::ios::binary | std::ios::trunc);
        out << kVerdictMagic << '\n'
            << "asset\t" << foundation::HexKey(v.asset, foundation::kHex16) << '\n'
            << "verdict\t" << (v.identical ? "identical" : "differs") << '\n'
            << "detail\t" << detail << '\n';
        if (v.counts) out << "counts\t" << v.counts->nodes << '\t' << v.counts->routes << '\t' << v.counts->stock_faults << '\n';
        if (!out) return false;
    }
    std::filesystem::rename(temp, file, ec);
    return !ec;
}

bool recompile_verified(const std::filesystem::path& dir, std::string_view graph_text, const NodeCatalog& catalog, u64 asset,
                        std::string_view stock_sha256, std::string_view toolset_version, std::string_view harness_version) {
    if (harness_version.empty() || stock_sha256.empty()) return false;
    const Result<AuthoredGraph> graph = parse_graph(graph_text);
    if (!graph.has_value()) return false;
    const Result<GeneratedModule> gen = recompile_source(graph.value(), catalog, asset);
    if (!gen.has_value()) return false;
    const std::optional<RecompileVerdict> v =
        read_recompile_verdict(recompile_verdict_file(dir, recompile_key(asset, gen.value().cpp, stock_sha256, toolset_version, harness_version)));
    return v && v->identical && v->asset == asset;
}

}  // namespace echo::script
