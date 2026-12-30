// `mod_load --drive-graph`: builds a checked-in graph's DLL at run time, then drives it like --drive.
// run_tests needs a stable DLL input, and a DLL checked in would go stale against the codegen.

#include "harness.hpp"

#include <echo/document-model/document.hpp>
#include <echo/foundation/keys.hpp>
#include <echo/scripting/build.hpp>
#include <echo/scripting/codegen.hpp>
#include <echo/scripting/graph_commands.hpp>

#include <chrono>
#include <cstdio>
#include <cstring>
#include <sstream>
#include <string>
#include <vector>

namespace es = echo::script;
namespace fs = std::filesystem;

int run_drive_graph(int argc, char** argv) {
    if (argc < 7) {
        std::printf("usage: mod_load --drive-graph <catalog-dir> <exit-pins.tsv> <graph file> <work-dir> <seconds> [--drive options and\n"
                    "                expectations, as for --drive]\n"
                    "       mod_load --drive-graph <catalog-dir> <exit-pins.tsv> <graph file> <work-dir> <scenario.scn> [--drive\n"
                    "                scenario options]: the scenario's splice rows are applied to the lowered graph first\n"
                    "       --stand-in-actors: every object the graph names is a stand-in whose nodeid is its id\n");
        return 64;
    }
    const fs::path graph_file = argv[4];
    const fs::path work = argv[5];
    const auto cat = es::NodeCatalog::load(argv[2], argv[3]);
    if (!cat.has_value()) {
        std::printf("DRIVE FAIL: catalogue: %s\n", cat.diagnostics().front().message.c_str());
        return 1;
    }
    std::ifstream in(graph_file, std::ios::binary);
    if (!in) {
        std::printf("DRIVE FAIL: cannot read %s\n", graph_file.string().c_str());
        return 1;
    }
    std::ostringstream text;
    text << in.rdbuf();
    const echo::Result<es::AuthoredGraph> graph = es::parse_graph(text.str());
    if (!graph.has_value()) {
        std::printf("DRIVE FAIL: %s does not parse: %s\n", graph_file.string().c_str(), graph.diagnostics().front().message.c_str());
        return 1;
    }
    const std::string name = graph_file.stem().string();
    // The harness has no level; --stand-in-actors gives every object the graph names a stand-in whose nodeid is its id,
    // so a graph planned on a level (screens picked) still lowers.
    bool stand_in_actors = false;
    std::vector<char*> drive_options;
    for (int i = 7; i < argc; ++i) {
        if (std::strcmp(argv[i], "--stand-in-actors") == 0) stand_in_actors = true;
        else drive_options.push_back(argv[i]);
    }
    echo::model::Document doc{};
    if (stand_in_actors) {
        for (const es::GraphNode& n : graph.value().nodes) {
            for (const auto& [port, lit] : n.literals) {
                if (lit.type != es::PinType::Actor || lit.external || lit.game_none || lit.bits == 0 || lit.bits > 0xFFFFFFFFull) continue;
                const auto id = static_cast<echo::ActorId>(static_cast<echo::u32>(lit.bits));
                if (echo::model::find_actor(doc, id) != nullptr) continue;
                doc.actors.push_back(echo::model::Actor{.id = id, .name = "drive_actor_" + std::to_string(lit.bits),
                                                        .nodeid = static_cast<echo::ActorNameHash>(lit.bits)});
            }
        }
    }
    const std::string drive_arg = argv[6];
    const bool scenario_mode = drive_arg.size() > 4 && drive_arg.compare(drive_arg.size() - 4, 4, ".scn") == 0;
    const auto codegen_start = std::chrono::steady_clock::now();
    const echo::Result<es::GeneratedModule> generated = es::generate(graph.value(), cat.value(), doc, name);
    const auto codegen_end = std::chrono::steady_clock::now();
    if (!generated.has_value()) {
        for (const auto& d : generated.diagnostics()) std::printf("DRIVE FAIL: generate: %s %s\n", d.code.c_str(), d.message.c_str());
        return 1;
    }
    const auto toolset = es::find_script_toolset();
    if (!toolset.ok()) {
        std::printf("DRIVE FAIL: %s\n", toolset.diagnostics().front().message.c_str());
        return 1;
    }
    const auto key = echo::keys::map_scoped("script_drive", name);
    const auto built = es::build_script_dll(toolset.value(), generated.value().cpp, key.value(), work / name);
    if (!built.ok()) {
        std::printf("DRIVE FAIL: build: %s\n", built.diagnostics().front().message.substr(0, 400).c_str());
        return 1;
    }
    std::printf("built %s from %s\n", built.value().dll.string().c_str(), graph_file.string().c_str());

    std::string dll = built.value().dll.string();
    std::string catalog_flag = "--catalog";
    std::vector<char*> drive_argv{argv[0], argv[1], dll.data(), argv[6]};
    if (scenario_mode) {
        drive_argv.push_back(catalog_flag.data());
        drive_argv.push_back(argv[2]);
    }
    drive_argv.insert(drive_argv.end(), drive_options.begin(), drive_options.end());
    return run_drive(static_cast<int>(drive_argv.size()), drive_argv.data());
}
