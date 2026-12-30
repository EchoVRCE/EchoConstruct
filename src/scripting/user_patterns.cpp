#include <echo/foundation/primitives.hpp>
#include <echo/scripting/user_patterns.hpp>

#include <echo/scripting/graph_starters.hpp>

#include <echo/document-model/duplicate_resource.hpp>

#include <charconv>
#include <fstream>
#include <map>
#include <set>
#include <system_error>

namespace echo::script {
namespace {

constexpr std::string_view kStockData =
    "This script contains the game's own script data, so it can't be saved as a file to share.";
constexpr std::string_view kDerived =
    "This script was copied from one of the game's own scripts, so it can't be saved as a file to share yet.";
constexpr std::string_view kNoStockCheck =
    "The editor can't compare this script with the game's files right now (are the game files set in Settings > Game?), "
    "so it can't be saved as a file to share.";

constexpr std::string_view kMagic       = "ecgraph 1";
constexpr std::string_view kDerivedLine = "derived_from\t";
constexpr std::string_view kMapLine     = "map\t";

std::vector<Diagnostic> refusal(std::string code, std::string message) {
    return {Diagnostic{Severity::Blocking, std::move(code), std::move(message), {}, {}}};
}

detail::PatternMutant mutant() noexcept { return detail::pattern_mutant(); }

// A header value is one line, its fields split by tabs.
std::string one_line(std::string_view text) {
    std::string out(text);
    for (char& c : out) {
        if (c == '\t' || c == '\r' || c == '\n') c = ' ';
    }
    return out;
}

bool is_object_ref(const Literal& lit) {
    return lit.type == PinType::Actor && !lit.game_none && !lit.external && lit.bits != 0 && lit.bits != kMissingActor;
}

std::string compose(const AuthoredGraph& graph, const ObjectNameOf& name_of, std::string_view title) {
    std::map<u64, std::string> names;
    for (const GraphNode& n : graph.nodes) {
        for (const auto& [port, lit] : n.literals) {
            if (is_object_ref(lit) && !names.contains(lit.bits)) names[lit.bits] = name_of ? one_line(name_of(lit.bits)) : std::string();
        }
    }
    std::string out(kMagic);
    out += '\n';
    if (!title.empty()) out += "title\t" + one_line(title) + "\n";
    for (const auto& [id, name] : names) out += "object\t" + std::to_string(id) + "\t" + name + "\n";
    out += "graph\n";
    out += serialize(graph);
    return out;
}

std::span<const u8> bytes_of(std::string_view text) { return {reinterpret_cast<const u8*>(text.data()), text.size()}; }

// The next line of `text` from `at`, without its line break; `at` moves past it.
std::string_view next_line(std::string_view text, std::size_t& at) {
    const std::size_t end  = text.find('\n', at);
    std::string_view  line = text.substr(at, end == std::string_view::npos ? std::string_view::npos : end - at);
    at = end == std::string_view::npos ? text.size() : end + 1;
    if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
    return line;
}

// "a\tb\tc" split at its first `count - 1` tabs.
std::vector<std::string_view> fields(std::string_view line, std::size_t count) {
    std::vector<std::string_view> out;
    while (out.size() + 1 < count) {
        const std::size_t tab = line.find('\t');
        if (tab == std::string_view::npos) break;
        out.push_back(line.substr(0, tab));
        line.remove_prefix(tab + 1);
    }
    out.push_back(line);
    return out;
}

// A file name a title can live under: the characters Windows refuses become '_'.
std::string file_stem(std::string_view title) {
    std::string out;
    for (const char c : title) {
        const bool refused = static_cast<unsigned char>(c) < 0x20 || std::string_view("<>:\"/\\|?*").find(c) != std::string_view::npos;
        out += refused ? '_' : c;
    }
    while (!out.empty() && (out.back() == ' ' || out.back() == '.')) out.pop_back();
    while (!out.empty() && out.front() == ' ') out.erase(out.begin());
    if (out.size() > 60) out.resize(60);
    return out.empty() ? std::string("My pattern") : out;
}

}  // namespace

bool graph_stock_content(const AuthoredGraph& g) {
    return !g.raw_edges.empty() || !g.raw_functions.empty() || !g.raw_variables.empty() || !g.literal_pool.empty()
           || !g.save_counters.empty() || !g.node_traces.empty() || g.entry_order.has_value();
}

std::string graph_share_refusal(const AuthoredGraph& graph, std::span<const u8> leaving, const StockCheck& stock) {
    if (mutant() == detail::PatternMutant::ProvenanceOnly) return stock.derived_mark ? std::string(kDerived) : std::string();
    if (graph_stock_content(graph)) return std::string(kStockData);
    if (stock.derived_mark) return std::string(kDerived);
    if (leaving.empty()) return {};
    if (!stock.block_in) return std::string(kNoStockCheck);
    if (stock.block_in(leaving)) return std::string(kStockData);
    return {};
}

Result<std::string> write_graph_file(const AuthoredGraph& graph, const ObjectNameOf& name_of, const StockCheck& stock) {
    const bool gated = mutant() != detail::PatternMutant::StockExport;
    if (std::string why = graph_share_refusal(graph, {}, stock); gated && !why.empty()) return refusal("SCR.GRAPHFILE.STOCK", std::move(why));
    std::string text = compose(graph, name_of, {});
    if (std::string why = graph_share_refusal(graph, bytes_of(text), stock); gated && !why.empty())
        return refusal("SCR.GRAPHFILE.STOCK", std::move(why));
    return text;
}

Result<GraphFile> read_graph_file(std::string_view text, const ObjectByName& by_name) {
    std::size_t at = 0;
    if (next_line(text, at) != kMagic) {
        return refusal("SCR.GRAPHFILE.NOT_A_FILE", "This is not an Echo graph file (.ecgraph): its first line is not \"ecgraph 1\".");
    }
    GraphFile file;
    std::map<u64, std::string> names;
    bool graph_found = false;
    while (at < text.size()) {
        const std::string_view line = next_line(text, at);
        if (line == "graph") {
            graph_found = true;
            break;
        }
        const std::vector<std::string_view> f = fields(line, 3);
        if (f[0] == "title" && f.size() >= 2) {
            file.notes.push_back({Severity::Info, "SCR.GRAPHFILE.TITLE", std::string(f[1]), {}, {}});
        } else if (f[0] == "derived_from" && f.size() >= 2) {
            file.notes.push_back({Severity::Info, "SCR.GRAPHFILE.DERIVED",
                                  "This graph was copied from " + std::string(f[1]) + ", one of the game's own scripts.", std::string(f[1]), {}});
        } else if (f[0] == "object" && f.size() == 3) {
            u64 id = 0;
            const auto parsed = std::from_chars(f[1].data(), f[1].data() + f[1].size(), id);
            if (parsed.ec == std::errc{}) names[id] = std::string(f[2]);
        }
        // Any other header line is from a later editor; this one reads what it knows.
    }
    if (!graph_found) return refusal("SCR.GRAPHFILE.NO_GRAPH", "This graph file ends before its graph.");
    Result<AuthoredGraph> parsed = parse_graph(text.substr(at));
    if (!parsed.has_value()) {
        std::vector<Diagnostic> why(parsed.diagnostics().begin(), parsed.diagnostics().end());
        if (why.empty()) why = refusal("SCR.GRAPHFILE.BAD_GRAPH", "This graph file's graph does not read.");
        return why;
    }
    file.graph = std::move(parsed.value());

    // Objects are found by name in the open map; the file's ids only key its names table.
    std::set<u64> listed;
    for (GraphNode& n : file.graph.nodes) {
        for (auto& [port, lit] : n.literals) {
            if (!is_object_ref(lit)) continue;
            const auto named = names.find(lit.bits);
            const std::string name = named == names.end() ? std::string() : named->second;
            const std::optional<u64> found = name.empty() || !by_name ? std::nullopt : by_name(name);
            if (mutant() == detail::PatternMutant::IdsNotNames) continue;
            if (found) {
                lit.bits = *found;
                continue;
            }
            const std::string shown = name.empty() ? std::string("Unnamed object (from the file)") : name;
            if (listed.insert(lit.bits).second) file.unresolved.push_back(shown);
            file.notes.push_back({Severity::Warning, "SCR.GRAPHFILE.UNRESOLVED",
                                  shown + " is not in this map, so " + n.type + "'s " + port + " is left unset: pick the object there.",
                                  std::to_string(n.id) + ":" + port, {}});
            lit.bits = 0;
        }
    }
    return file;
}

Status save_user_pattern(const std::filesystem::path& folder, std::string_view title, const AuthoredGraph& selection,
                         const ObjectNameOf& name_of) {
    if (graph_stock_content(selection)) return Status(refusal("SCR.PATTERN.STOCK", std::string(kStockData)));
    if (selection.nodes.empty()) return Status(refusal("SCR.PATTERN.EMPTY", "Select the nodes to keep as a pattern first."));
    if (folder.empty()) {
        return Status(refusal("SCR.PATTERN.NO_FOLDER",
                              "The editor has no folder for your patterns on this PC (LOCALAPPDATA is not set), so the pattern was not saved."));
    }
    std::error_code ec;
    std::filesystem::create_directories(folder, ec);
    const std::string stem = file_stem(title);
    std::filesystem::path file;
    for (int k = 1;; ++k) {
        const std::string name = k == 1 ? stem : stem + " (" + std::to_string(k) + ")";
        file = folder / std::filesystem::path(std::u8string(name.begin(), name.end()) + u8".ecgraph");
        if (!std::filesystem::exists(file, ec)) break;
    }
    const std::string text = compose(selection, name_of, title.empty() ? std::string_view(stem) : title);
    std::filesystem::path partial = file;
    partial += ".partial";
    {
        std::ofstream out(partial, std::ios::binary | std::ios::trunc);
        out.write(text.data(), static_cast<std::streamsize>(text.size()));
        if (!out) {
            std::filesystem::remove(partial, ec);
            return Status(refusal("SCR.PATTERN.WRITE", "The pattern could not be written to " + echo::path_utf8(folder) + "."));
        }
    }
    std::filesystem::rename(partial, file, ec);
    if (ec) {
        std::filesystem::remove(partial, ec);
        return Status(refusal("SCR.PATTERN.WRITE", "The pattern could not be written to " + echo::path_utf8(folder) + "."));
    }
    return {};
}

std::string clipboard_text(const AuthoredGraph& clip, const std::optional<std::string>& derived_from, std::string_view map,
                           const ObjectNameOf& name_of) {
    std::string out;
    if (derived_from && mutant() != detail::PatternMutant::PasteUnmarked) out = std::string(kDerivedLine) + one_line(*derived_from) + "\n";
    if (map.empty()) return out + serialize(clip);
    return out + std::string(kMapLine) + one_line(map) + "\n" + compose(clip, name_of, {});
}

Result<ClipboardGraph> parse_clipboard(std::string_view text, std::string_view open_map, const ObjectByName& by_name) {
    ClipboardGraph clip;
    if (text.starts_with(kDerivedLine)) {
        std::size_t at = 0;
        const std::string_view line = next_line(text, at);
        clip.derived_from = std::string(line.substr(kDerivedLine.size()));
        text.remove_prefix(at);
    }
    if (text.starts_with(kMapLine)) {
        std::size_t at = 0;
        const std::string_view map = next_line(text, at).substr(kMapLine.size());
        if (map != open_map) {
            Result<GraphFile> read = read_graph_file(text.substr(at), by_name);
            if (!read.has_value()) return std::vector<Diagnostic>(read.diagnostics().begin(), read.diagnostics().end());
            clip.graph      = std::move(read.value().graph);
            clip.unresolved = std::move(read.value().unresolved);
            return clip;
        }
        // The map it was copied from: its object ids hold, also for objects renamed since or sharing a name.
        while (at < text.size() && next_line(text, at) != "graph") {}
        text.remove_prefix(at);
    }
    Result<AuthoredGraph> parsed = parse_graph(text);
    if (!parsed.has_value()) return std::vector<Diagnostic>(parsed.diagnostics().begin(), parsed.diagnostics().end());
    clip.graph = std::move(parsed.value());
    return clip;
}

model::DerivedMark graph_derived_mark(std::string_view graph, std::string_view stock_source) {
    model::DerivedMark mark;
    mark.kind       = model::ResourceKind::ScriptGraph;
    mark.name       = ResourceNameHash{static_cast<u64>(rad_hash(graph))};
    mark.stock_name = static_cast<u64>(rad_hash(stock_source));
    return mark;
}

bool graph_marked(const model::Document& doc, std::string_view graph) {
    return model::find_derived_mark(doc, model::ResourceKind::ScriptGraph, ResourceNameHash{static_cast<u64>(rad_hash(graph))}) != nullptr;
}

std::optional<model::DerivedMark> paste_mark(const ClipboardGraph& clip, std::string_view target_name, const AuthoredGraph& target,
                                             bool target_marked) {
    if (!clip.derived_from || graph_stock_content(target) || target_marked) return std::nullopt;
    if (mutant() == detail::PatternMutant::PasteDropsMark) return std::nullopt;
    return graph_derived_mark(target_name, *clip.derived_from);
}

}  // namespace echo::script
