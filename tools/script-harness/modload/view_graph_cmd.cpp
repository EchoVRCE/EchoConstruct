// mod_load --view-graph <corpus> <node_classes.tsv|-> <asset>...|all [--min-classed <asset|all>:<count>]...
//         [--mutate misaligned-classes|drop-nodes|drop-frame-locals]
// Opens each stock script as a Tier C view twice, cold then cached, and checks: every exit the runtime lift
// finds is drawn between drawn nodes, every node has a label (its class, else "Unknown node <id>"), every
// table class sits on its own node (so the PDB read agrees with the table), cold (table load included) < 10 s,
// cached < 0.2 s, and each --min-classed floor holds. `-` opens without the fallback table: classes come from
// the container's own PDB only. The mutants must FAIL.
#include "harness.hpp"

#include <echo/scripting/view_graph.hpp>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>

namespace fs = std::filesystem;
namespace es = echo::script;
using echo::u64;

namespace {

// The mutant view: every seventh node is lost along with the exits touching it.
void drop_every_seventh_node(es::ViewGraph& view) {
    std::unordered_set<u64> dropped;
    std::vector<es::NodeInstance> nodes;
    std::vector<es::NodePosition> positions;
    for (std::size_t i = 0; i < view.graph.nodes.size(); ++i) {
        if (i % 7 == 3) {
            dropped.insert(view.graph.nodes[i].id.raw);
            continue;
        }
        nodes.push_back(view.graph.nodes[i]);
        if (i < view.positions.size()) positions.push_back(view.positions[i]);
    }
    std::erase_if(view.graph.execution_edges, [&](const es::ExecutionEdge& e) {
        return dropped.contains(e.from.raw) || dropped.contains(e.to.raw);
    });
    view.graph.nodes = std::move(nodes);
    view.positions = std::move(positions);
}

}  // namespace

int run_view_graph(int argc, char** argv) {
    if (argc < 5) {
        std::printf("VIEW-GRAPH.FAIL usage: mod_load --view-graph <corpus> <node_classes.tsv|-> <asset>...|all "
                    "[--min-classed <asset|all>:<count>]... [--mutate misaligned-classes|drop-nodes|drop-frame-locals]\n");
        return 1;
    }
    using clock = std::chrono::steady_clock;
    const auto seconds_since = [](clock::time_point t) { return std::chrono::duration<double>(clock::now() - t).count(); };
    const fs::path corpus = argv[2];
    bool misaligned = false;
    bool drop_nodes = false;
    bool every_script = false;
    es::ViewGraphOptions options;
    std::vector<u64> assets;
    std::unordered_map<std::string, std::size_t> floors;   // asset hex or "all" -> minimum classed nodes
    for (int i = 4; i < argc; ++i) {
        if (std::strcmp(argv[i], "--min-classed") == 0 && i + 1 < argc) {
            const std::string_view spec = argv[++i];
            const std::size_t colon = spec.find(':');
            if (colon == std::string_view::npos) {
                std::printf("VIEW-GRAPH.FAIL --min-classed `%s` is not <asset|all>:<count>\n", argv[i]);
                return 1;
            }
            std::string_view key = spec.substr(0, colon);
            if (key.starts_with("0x")) key.remove_prefix(2);
            floors[std::string(key)] = std::strtoull(argv[i] + colon + 1, nullptr, 10);
            continue;
        }
        if (std::strcmp(argv[i], "all") == 0) {
            every_script = true;
            for (const auto& entry : fs::directory_iterator(corpus / "StreamingScriptWin10")) {
                const std::string name = entry.path().filename().string();
                if (name.size() == 22 && name.starts_with("0x") && name.ends_with(".bin"))
                    assets.push_back(std::strtoull(name.substr(2, 16).c_str(), nullptr, 16));
            }
            continue;
        }
        if (std::strcmp(argv[i], "--mutate") == 0 && i + 1 < argc) {
            const std::string_view mode = argv[++i];
            if (mode == "misaligned-classes") {
                misaligned = true;
            } else if (mode == "drop-nodes") {
                drop_nodes = true;
            } else if (mode == "drop-frame-locals") {
                options.pdb_frame_locals = false;
            } else {
                std::printf("VIEW-GRAPH.FAIL unknown mutant `%s`\n", argv[i]);
                return 1;
            }
            continue;
        }
        char* end = nullptr;
        const u64 asset = std::strtoull(argv[i], &end, 16);
        if (std::strlen(argv[i]) != 16 || *end != '\0') {
            std::printf("VIEW-GRAPH.FAIL `%s` is not a 16-digit asset id\n", argv[i]);
            return 1;
        }
        assets.push_back(asset);
    }

    const bool with_table = std::strcmp(argv[3], "-") != 0;
    const auto load_start = clock::now();
    auto loaded = with_table ? es::NodeClassTable::load(argv[3]) : echo::Result<es::NodeClassTable>{es::NodeClassTable{}};
    const double load_seconds = seconds_since(load_start);
    if (!loaded.ok()) {
        std::printf("VIEW-GRAPH.FAIL %s\n", loaded.diagnostics().front().message.c_str());
        return 1;
    }
    const es::NodeClassTable& truth = loaded.value();
    es::NodeClassTable classes = truth;
    if (misaligned) {
        for (const u64 asset : assets) {
            const auto rows = truth.rows_for(asset);
            std::vector<es::NodeClassRow> shifted(rows.begin(), rows.end());
            for (std::size_t i = 0; i < shifted.size(); ++i) shifted[i].type_class = rows[(i + 1) % rows.size()].type_class;
            classes.set_rows(asset, std::move(shifted));
        }
    }

    std::vector<std::string> failures;
    std::size_t total_nodes = 0;
    std::size_t total_classed = 0;
    std::size_t total_pdb = 0;
    double slowest_cold = 0.0;
    double slowest_cached = 0.0;
    for (const u64 asset : assets) {
        const std::string id = es::hex64(asset);
        const auto cold_start = clock::now();
        auto cold = es::view_graph(corpus, asset, classes, options);
        const double cold_seconds = load_seconds + seconds_since(cold_start);
        if (!cold.ok()) {
            failures.push_back(id + " " + cold.diagnostics().front().code + ": " + cold.diagnostics().front().message);
            continue;
        }
        const auto cached_start = clock::now();
        auto cached = es::view_graph(corpus, asset, classes, options);
        const double cached_seconds = seconds_since(cached_start);
        es::ViewGraph view = *cold.value();
        if (drop_nodes) drop_every_seventh_node(view);

        std::unordered_map<u64, std::size_t> index_of;
        for (std::size_t i = 0; i < view.graph.nodes.size(); ++i) index_of.emplace(view.graph.nodes[i].id.raw, i);
        std::set<std::pair<u64, u64>> drawn;
        std::size_t dangling = 0;
        for (const es::ExecutionEdge& e : view.graph.execution_edges) {
            drawn.emplace(e.from.raw, e.to.raw);
            dangling += !index_of.contains(e.from.raw) || !index_of.contains(e.to.raw);
        }
        std::size_t lost_exits = 0;
        for (const auto& exit : view.lifted_exits) lost_exits += !drawn.contains(exit);
        std::size_t classed = 0;
        std::size_t unlabelled = 0;
        for (const es::NodeInstance& node : view.graph.nodes) {
            classed += !node.type_class.empty();
            unlabelled += es::node_label(node).empty();
        }
        std::size_t misplaced = 0;
        const auto rows = truth.rows_for(asset);
        for (const es::NodeClassRow& row : rows) {
            const auto at = index_of.find(row.node);
            // a string accessor's return buffer is not a node: the lift drops it, so the view must too
            if (row.type_class == "STRINGOUTPUT")
                misplaced += at != index_of.end();
            else
                misplaced += at == index_of.end() || view.graph.nodes[at->second].type_class != row.type_class;
        }

        const double coverage = view.graph.nodes.empty() ? 0.0 : 100.0 * double(classed) / double(view.graph.nodes.size());
        if (!every_script)
            std::printf("VIEW-GRAPH %s nodes %zu classed %zu (%.1f%%) pdb %zu unknown %zu exits drawn %zu lifted %zu cold %.3fs cached %.4fs\n",
                        id.c_str(), view.graph.nodes.size(), classed, coverage, view.classes_from_pdb,
                        view.graph.nodes.size() - classed, view.graph.execution_edges.size(), view.lifted_exits.size(),
                        cold_seconds, cached_seconds);
        total_nodes += view.graph.nodes.size();
        total_classed += classed;
        total_pdb += view.classes_from_pdb;
        slowest_cold = std::max(slowest_cold, cold_seconds);
        slowest_cached = std::max(slowest_cached, cached_seconds);
        if (const auto floor = floors.find(id.substr(2)); floor != floors.end() && classed < floor->second)
            failures.push_back(id + " classed " + std::to_string(classed) + " is below the floor " + std::to_string(floor->second));
        if (with_table && rows.empty()) failures.push_back(id + " has no rows in the node class table");
        if (!every_script && view.lifted_exits.empty()) failures.push_back(id + " lifted no exits");
        if (view.positions.size() != view.graph.nodes.size()) failures.push_back(id + " has positions for only some nodes");
        if (dangling != 0) failures.push_back(id + ": " + std::to_string(dangling) + " drawn exits end at a node that is not drawn");
        if (lost_exits != 0)
            failures.push_back(id + ": " + std::to_string(lost_exits) + " of " + std::to_string(view.lifted_exits.size()) +
                               " lifted exits are not drawn");
        if (unlabelled != 0) failures.push_back(id + ": " + std::to_string(unlabelled) + " nodes have no label");
        if (misplaced != 0)
            failures.push_back(id + ": " + std::to_string(misplaced) + " of " + std::to_string(rows.size()) +
                               " recovered classes are not on their node");
        if (!cached.ok() || cached.value() != cold.value()) failures.push_back(id + " second open did not come from the cache");
        if (cold_seconds >= 10.0) failures.push_back(id + " cold open took " + std::to_string(cold_seconds) + " s");
        if (cached_seconds >= 0.2) failures.push_back(id + " cached open took " + std::to_string(cached_seconds) + " s");
    }
    std::printf("VIEW-GRAPH.TOTAL scripts %zu nodes %zu classed %zu (%.1f%%) pdb %zu slowest cold %.3fs cached %.4fs\n",
                assets.size(), total_nodes, total_classed,
                total_nodes == 0 ? 0.0 : 100.0 * double(total_classed) / double(total_nodes), total_pdb, slowest_cold,
                slowest_cached);
    if (const auto floor = floors.find("all"); floor != floors.end() && total_classed < floor->second)
        failures.push_back("all classed " + std::to_string(total_classed) + " is below the floor " + std::to_string(floor->second));
    if (!failures.empty()) {
        for (std::size_t i = 0; i < failures.size() && i < 10; ++i) std::printf("  %s\n", failures[i].c_str());
        std::printf("VIEW-GRAPH.FAIL %zu problem(s)\n", failures.size());
        return 1;
    }
    std::printf("VIEW-GRAPH.PASS %zu script(s)\n", assets.size());
    return 0;
}
