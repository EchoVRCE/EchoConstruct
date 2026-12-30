#include <echo/scripting/view_graph.hpp>
#include <echo/foundation/data_overlay.hpp>
#include <echo/foundation/id_name.hpp>
#include <echo/foundation/primitives.hpp>

#include <echo/scripting/lift.hpp>
#include <echo/scripting/lift_facts.hpp>
#include <echo/scripting/script_module.hpp>

#include <algorithm>
#include <charconv>
#include <cstdio>
#include <deque>
#include <fstream>
#include <map>
#include <mutex>
#include <optional>
#include <set>

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <bcrypt.h>

namespace echo::script {
namespace {

namespace fs = std::filesystem;

Diagnostic refusal(std::string code, std::string message, u64 asset) {
    return Diagnostic{Severity::Blocking, std::move(code), std::move(message), hex64(asset), {}};
}

template <class T>
std::vector<Diagnostic> diagnostics_of(const Result<T>& r) {
    return {r.diagnostics().begin(), r.diagnostics().end()};
}

std::optional<u64> parse_hex(std::string_view s) {
    u64 v = 0;
    const char* end = s.data() + s.size();
    const auto r = std::from_chars(s.data(), end, v, 16);
    if (s.empty() || r.ec != std::errc{} || r.ptr != end) return std::nullopt;
    return v;
}

std::string sha256_hex(const std::vector<u8>& bytes) {
    unsigned char digest[32]{};
    if (BCryptHash(BCRYPT_SHA256_ALG_HANDLE, nullptr, 0, const_cast<PUCHAR>(bytes.data()),
                   static_cast<ULONG>(bytes.size()), digest, sizeof digest) != 0)
        return {};
    static constexpr char kDigits[] = "0123456789abcdef";
    std::string out;
    out.reserve(64);
    for (const unsigned char c : digest) {
        out += kDigits[c >> 4];
        out += kDigits[c & 15];
    }
    return out;
}

std::vector<NodePosition> layered_layout(const ScriptGraph& g) {
    constexpr float kColumn = 240.0f;
    constexpr float kRow = 96.0f;
    constexpr u32 kLooseColumns = 8;
    const u32 n = static_cast<u32>(g.nodes.size());
    std::unordered_map<u64, u32> index;
    index.reserve(n);
    for (u32 i = 0; i < n; ++i) index.emplace(g.nodes[i].id.raw, i);

    std::vector<std::vector<u32>> next(n);
    std::vector<u32> incoming(n, 0);
    std::vector<bool> linked(n, false);
    for (const Transition& t : g.execution_edges) {
        const auto from = index.find(t.from.raw);
        const auto to = index.find(t.to.raw);
        if (from == index.end() || to == index.end()) continue;
        next[from->second].push_back(to->second);
        ++incoming[to->second];
        linked[from->second] = true;
        linked[to->second] = true;
    }

    // Entry nodes open lanes first; a node still unplaced after them sits on a cycle with no entry.
    std::vector<u32> lane_starts;
    for (u32 i = 0; i < n; ++i) if (linked[i] && incoming[i] == 0) lane_starts.push_back(i);
    for (u32 i = 0; i < n; ++i) if (linked[i]) lane_starts.push_back(i);

    std::vector<NodePosition> pos(n);
    std::vector<bool> placed(n, false);
    std::vector<u32> rows_at_depth;
    std::deque<std::pair<u32, u32>> queue;
    float lane_top = 0.0f;
    for (const u32 start : lane_starts) {
        if (placed[start]) continue;
        rows_at_depth.clear();
        u32 lane_rows = 0;
        placed[start] = true;
        queue.emplace_back(start, 0u);
        while (!queue.empty()) {
            const auto [i, depth] = queue.front();
            queue.pop_front();
            if (rows_at_depth.size() <= depth) rows_at_depth.resize(depth + 1, 0);
            const u32 row = rows_at_depth[depth]++;
            lane_rows = std::max(lane_rows, row + 1);
            pos[i] = {static_cast<float>(depth) * kColumn, lane_top + static_cast<float>(row) * kRow};
            for (const u32 j : next[i]) {
                if (placed[j]) continue;
                placed[j] = true;
                queue.emplace_back(j, depth + 1);
            }
        }
        lane_top += static_cast<float>(lane_rows + 1) * kRow;
    }
    // Nodes no exit reaches (expressions, data-only nodes) share one grid lane at the bottom.
    u32 loose = 0;
    for (u32 i = 0; i < n; ++i) {
        if (linked[i]) continue;
        pos[i] = {static_cast<float>(loose % kLooseColumns) * kColumn,
                  lane_top + static_cast<float>(loose / kLooseColumns) * kRow};
        ++loose;
    }
    return pos;
}

}  // namespace

Result<NodeClassTable> NodeClassTable::load(const fs::path& tsv) {
    std::ifstream in(tsv, std::ios::binary);
    if (!in) return std::vector{refusal("SCR.VIEW.NO_CLASSES", "cannot read the node class table " + echo::path_utf8(tsv), 0)};
    NodeClassTable table;
    std::string line;
    u32 line_no = 0;
    while (std::getline(in, line)) {
        ++line_no;
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line[0] == '#' || line.rfind("asset\t", 0) == 0) continue;
        std::string_view rest = line;
        std::string_view field[4];
        u32 count = 0;
        bool extra = false;
        for (;;) {
            const std::size_t tab = rest.find('\t');
            if (count == 4) { extra = true; break; }
            field[count++] = rest.substr(0, tab);
            if (tab == std::string_view::npos) break;
            rest.remove_prefix(tab + 1);
        }
        const auto asset = parse_hex(field[0]);
        const auto node = parse_hex(field[1]);
        if (extra || count != 4 || !asset || !node || (field[3] != "0" && field[3] != "1"))
            return std::vector{refusal("SCR.VIEW.BAD_CLASS_ROW", echo::path_utf8(tsv.filename()) + " line " + std::to_string(line_no) +
                                                                     " is not `asset node class body`", 0)};
        table.by_asset_[*asset].push_back({*node, std::string(field[2]), field[3] == "1"});
    }
    return table;
}

std::span<const NodeClassRow> NodeClassTable::rows_for(u64 asset) const {
    const auto it = by_asset_.find(asset);
    if (it == by_asset_.end()) return {};
    return it->second;
}

Result<std::shared_ptr<const ViewGraph>> view_graph(const fs::path& corpus, u64 asset, const NodeClassTable& fallback,
                                                    ViewGraphOptions options) {
    const fs::path path = echo::data_file(corpus, "StreamingScriptWin10", foundation::deployed_game_name(asset).value_or(std::string()), asset);
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    if (!in)
        return std::vector{refusal("SCR.VIEW.NO_SCRIPT", "The game's script " + hex64(asset) + " is not in " +
                                                             echo::path_utf8(path.parent_path()) + ".", asset)};
    std::vector<u8> container(static_cast<std::size_t>(in.tellg()));
    in.seekg(0);
    in.read(reinterpret_cast<char*>(container.data()), static_cast<std::streamsize>(container.size()));
    if (!in) return std::vector{refusal("SCR.VIEW.NO_SCRIPT", "cannot read " + echo::path_utf8(path), asset)};

    const std::string digest = sha256_hex(container);
    const std::string key = digest + ":" + hex64(asset) + (options.pdb_frame_locals ? "" : ":no-frame-locals");
    static std::mutex cache_mutex;
    static std::unordered_map<std::string, std::shared_ptr<const ViewGraph>> cache;
    {
        std::lock_guard lock(cache_mutex);
        if (const auto hit = cache.find(key); hit != cache.end()) return hit->second;
    }

    Result<ScriptModule> module =
        ScriptModule::open(std::move(container), hex64(asset), ModuleReadOptions{options.pdb_frame_locals});
    if (!module.has_value()) return diagnostics_of(module);
    LiftFacts facts;
    facts.asset = hex64(asset);
    if (const Result<LiftStats> lifted = lift_next_node(module.value(), facts); !lifted.has_value())
        return diagnostics_of(lifted);

    const auto& pdb_classes = module.value().node_classes();
    std::map<u64, std::string> classes(pdb_classes.begin(), pdb_classes.end());
    std::set<u64> bodies;
    for (const u64 node : module.value().node_ids()) bodies.insert(node);
    for (const NodeClassRow& row : fallback.rows_for(asset)) {
        if (row.has_body) bodies.insert(row.node);
        if (!row.type_class.empty()) classes.try_emplace(row.node, row.type_class);
    }
    for (const u64 node : bodies) facts.bodies.push_back(LiftedBody{{}, {}, node});
    LiftedBody class_body{"node_classes", {}};
    for (const auto& [node, type_class] : classes) {
        // An accessor's string return buffer, not a node: assemble refuses it outside its accessor.
        if (type_class == "STRINGOUTPUT") continue;
        class_body.locals.push_back(LiftedLocal{{}, type_class, 0, 0, node});
    }
    facts.bodies.push_back(std::move(class_body));
    std::vector<std::pair<u64, u64>> lifted_exits;
    for (const LiftedExitEntry& e : facts.exit_table) lifted_exits.emplace_back(e.from, e.to);
    for (const LiftedDefaultExit& e : facts.default_exits) lifted_exits.emplace_back(e.from, e.to);
    std::sort(lifted_exits.begin(), lifted_exits.end());
    lifted_exits.erase(std::unique(lifted_exits.begin(), lifted_exits.end()), lifted_exits.end());
    Result<ScriptGraph> graph = assemble_graph(facts);
    if (!graph.has_value()) return diagnostics_of(graph);

    auto view = std::make_shared<ViewGraph>();
    view->asset = asset;
    view->container_sha256 = digest;
    view->graph = std::move(graph.value());
    view->lifted_exits = std::move(lifted_exits);
    for (const NodeInstance& node : view->graph.nodes) {
        view->classes_recovered += !node.type_class.empty();
        view->classes_from_pdb += pdb_classes.contains(node.id.raw);
    }
    view->positions = layered_layout(view->graph);

    std::lock_guard lock(cache_mutex);
    return cache.emplace(key, std::shared_ptr<const ViewGraph>(std::move(view))).first->second;
}

std::string node_label(const NodeInstance& node, std::size_t position) {
    if (!node.type_class.empty()) return node.type_class;
    return position == 0 ? std::string("Unknown node") : "Unknown node #" + std::to_string(position);
}

}  // namespace echo::script
