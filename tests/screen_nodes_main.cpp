// U2 (SCRIPTING_V3): the screen nodes Set Screen Text, Set Screen Colour and Show Screen, bound to a canvas
// component and element, in a level graph that compiles and passes the host check.
//
// Usage: screen_nodes_tests <corpus> <scratch> [--mutant wrong-type]
//   wrong-type: Show Screen is authored as EnableCanvasNode (the stock alias, not the registered type).

#include <algorithm>
#include <bit>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include <echo/assembler/script_stage.hpp>
#include <echo/foundation/primitives.hpp>
#include <echo/scripting/build.hpp>
#include <echo/scripting/codegen.hpp>
#include <echo/scripting/graph_commands.hpp>
#include <echo/scripting/host_check.hpp>
#include <echo/scripting/screen_nodes.hpp>
#include <ui/session.hpp>
#include "scratch_guard.hpp"

namespace fs = std::filesystem;
namespace es = echo::script;

namespace {

int failures = 0;

void check(bool ok, const std::string& what) {
    std::printf("%s  %s\n", ok ? "PASS" : "FAIL", what.c_str());
    if (!ok) ++failures;
}

void print(std::span<const echo::Diagnostic> ds) {
    for (const echo::Diagnostic& d : ds) std::printf("       %s: %s\n", d.code.c_str(), d.message.c_str());
}

std::string read_text(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    return {std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()};
}

std::optional<es::AuthoredGraph> edited(const es::Edit& e) {
    if (!e.graph) std::printf("       refused: %s\n", e.refusal.c_str());
    return e.graph;
}

echo::u64 hash(std::string_view s) { return static_cast<echo::u64>(echo::rad_hash(s)); }

const es::Literal* literal(const es::GraphNode& n, const std::string& port) {
    const auto it = n.literals.find(port);
    return it == n.literals.end() ? nullptr : &it->second;
}

}  // namespace

int main(int argc, char** argv) {
    const bool wrong_type = argc == 5 && std::string_view(argv[3]) == "--mutant" && std::string_view(argv[4]) == "wrong-type";
    if (argc != 3 && !wrong_type) {
        std::printf("usage: screen_nodes_tests <corpus> <scratch> [--mutant wrong-type]\n");
        return 2;
    }
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    const char* const kUsage = "usage: screen_nodes_tests <corpus> <scratch> [--mutant wrong-type]";
    if (!echo::test::positional_paths_ok(argc, argv, 1, 2, kUsage) || !echo::test::input_exists(argv[1], kUsage)) return 2;
    const fs::path corpus = argv[1], scratch = argv[2];
    const fs::path source = ECHO_SOURCE_DIR;
    std::error_code ec;
    if (!echo::test::claim_scratch(scratch, {corpus})) return 2;
    std::printf("U2 SCREEN NODES\n");

    auto loaded = es::NodeCatalog::load(source / "tools" / "script-harness" / "catalog", source / "data" / "script_exit_pins.tsv");
    check(loaded.has_value(), "the node catalogue loads");
    if (!loaded.has_value()) return print(loaded.diagnostics()), 1;
    const es::NodeCatalog& cat = loaded.value();

    for (const es::ScreenNodeInfo& n : es::screen_nodes()) {
        const es::NodeTypeInfo* e = cat.find(n.type);
        check(e && e->unsupported.empty() && e->alias_of.empty(),
              std::string(n.friendly) + " lowers to the registered, compilable " + std::string(n.type));
    }
    // the catalogue keeps stock's ENABLECANVASNODE spelling only as an alias of EnableComponentNode's hash
    const es::NodeTypeInfo* canvas = cat.find("EnableCanvasNode");
    check(!canvas || canvas->alias_of == "EnableComponentNode",
          "EnableCanvasNode is at most an alias of EnableComponentNode, not a type of its own (Show Screen cannot be it)");
    const es::NodeTypeInfo* text = cat.find("SetText2Node");
    const es::NodeTypeInfo* colour = cat.find("SetColorUINode");
    const es::NodeTypeInfo* enable = cat.find("EnableComponentNode");
    check(text && text->friendly == "Set Screen Text" && colour && colour->friendly == "Set Screen Colour",
          "the palette names SetText2Node and SetColorUINode by their screen names");
    check(enable && enable->friendly != "Show Screen", "the general EnableComponentNode keeps its own name");

    // The type Show Screen passes is the one a stock graph passes when it shows a canvas.
    {
        echo::Result<es::AuthoredGraph> stock = es::parse_graph(read_text(source / "data" / "scripts" / "imported" / "9a69cb25110dbd29.graph"));
        bool seen = false;
        if (stock.has_value()) {
            for (const es::GraphNode& n : stock.value().nodes) {
                const es::Literal* t = literal(n, "type");
                const es::Literal* c = literal(n, "component");
                seen |= n.type == "EnableComponentNode" && t && c && t->bits == hash(es::kStockCanvasComponentType) &&
                        c->bits == t->bits;
            }
        }
        check(seen, "a stock EnableComponentNode shows a canvas with type = component = " + std::string(es::kStockCanvasComponentType));
    }

    echo::ui::EditorSession session;
    session.set_corpus(corpus);
    session.load_names(source / "recon" / "name_recovery" / "symbol_pool.txt");
    session.add_level_roster(source / "recon" / "name_recovery" / "level_names.json");
    const echo::Status opened = session.open_stock_level(corpus, "mpl_arena_a");
    check(opened.ok(), "opened mpl_arena_a");
    if (!opened.ok()) return print(opened.diagnostics()), 1;
    const std::optional<echo::ActorId> host = session.level_script_host();
    check(host.has_value(), "the level has a script host");
    if (!host) return 1;

    const std::optional<es::ScreenBinding> bound = es::screen_binding(session.document(), *host, "canvasui", "title");
    check(bound && bound->nodeid != echo::ActorNameHash{} &&
              echo::model::find_actor_by_nodeid(session.document(), bound->nodeid) ==
                  echo::model::find_actor(session.document(), *host),
          "the script host's binding carries its nodeid");
    if (!bound) return 1;
    const es::ScreenBinding& binding = *bound;
    {
        es::AuthoredGraph empty;
        empty.nodes.push_back({1, std::string(es::kOnStartType), 0, 0, {}});
        const es::Edit no_element = es::add_screen_node(empty, cat, es::ScreenNode::SetText, 200, 0, {*host, binding.nodeid, "canvasui", ""});
        check(!no_element.graph && no_element.refusal.find("canvas element") != std::string::npos,
              "Set Screen Text without an element refuses: " + no_element.refusal);
        const es::Edit no_component = es::add_screen_node(empty, cat, es::ScreenNode::Show, 200, 0, {*host, binding.nodeid, "", ""});
        check(!no_component.graph, "Show Screen without a component refuses: " + no_component.refusal);
        const es::Edit no_nodeid = es::add_screen_node(empty, cat, es::ScreenNode::Show, 200, 0, {*host, {}, "canvasui", ""});
        check(!no_nodeid.graph && no_nodeid.refusal.find("nodeid") != std::string::npos,
              "Show Screen without the actor's nodeid refuses: " + no_nodeid.refusal);
    }

    // On Start -> Set Screen Text -> Set Screen Colour -> Show Screen.
    std::optional<es::AuthoredGraph> g = es::AuthoredGraph{};
    g->nodes.push_back({1, std::string(es::kOnStartType), 0, 0, {}});
    g = edited(es::add_screen_node(*g, cat, es::ScreenNode::SetText, 200, 0, binding));
    if (g) g = edited(es::set_literal(*g, cat, 2, "text", {es::PinType::FixedText, 0, "EMK2-U2"}));
    if (g) g = edited(es::add_screen_node(*g, cat, es::ScreenNode::SetColour, 400, 0, binding));
    for (const auto& [port, value] : {std::pair{"color.x", 0.2f}, {"color.y", 0.8f}, {"color.z", 0.4f}}) {
        if (g) g = edited(es::set_literal(*g, cat, 3, port, {es::PinType::Real, std::bit_cast<echo::u32>(value), {}}));
    }
    if (g) g = edited(es::add_screen_node(*g, cat, es::ScreenNode::Show, 600, 0, binding));
    if (g) g = edited(es::connect_exec(*g, cat, 1, 0, 2));
    if (g) g = edited(es::connect_exec(*g, cat, 2, 0, 3));
    if (g) g = edited(es::connect_exec(*g, cat, 3, 0, 4));
    check(g.has_value(), "the screen graph is authored through the editor's graph edits");
    if (!g) return 1;

    const es::GraphNode& show = g->nodes.back();
    const es::Literal* show_type = literal(show, "type");
    const es::Literal* show_component = literal(show, "component");
    const es::Literal* text_element = literal(g->nodes[1], "uiitemname");
    check(show.type == "EnableComponentNode" && show_type && show_type->bits == hash("SharedCanvasUI") && show_component &&
              show_component->bits == hash("canvasui"),
          "Show Screen binds the canvas component with stock's canvas type");
    const es::Literal* show_actor = literal(show, "actor");
    check(show_actor && show_actor->type == es::PinType::Symbol && show_actor->bits == static_cast<echo::u64>(binding.nodeid),
          "Show Screen names the actor by its nodeid symbol");
    check(text_element && text_element->type == es::PinType::Symbol && text_element->bits == hash("title"),
          "Set Screen Text binds the canvas element");

    if (wrong_type) g->nodes.back().type = "EnableCanvasNode";

    auto gen = es::generate(*g, cat, session.document(), echo::keys::map_scoped("emk2_u2", "screen").value().name);
    check(gen.has_value(), "the screen graph generates");
    if (!gen.has_value()) return print(gen.diagnostics()), 1;
    // EnableCanvasNode now loads as an alias with EnableComponentNode's hash, so it builds and hosts: only the
    // generated type list (bind-class spellings) tells the alias from the registered type
    const std::vector<std::string>& generated = gen.value().types;
    const auto generates = [&](std::string_view bind_class) {
        return std::find(generated.begin(), generated.end(), bind_class) != generated.end();
    };
    check(generates("ENABLECOMPONENTNODE") && !generates("ENABLECANVASNODE"),
          "the screen graph generates Show Screen as the registered EnableComponentNode");
    const echo::Result<es::MsvcToolset> toolset = es::find_script_toolset();
    check(toolset.has_value(), "the pinned script toolset is installed");
    if (!toolset.has_value()) return print(toolset.diagnostics()), 1;
    auto built = es::build_script_dll(toolset.value(), echo::script_build_source(gen.value().cpp),
                                      echo::keys::map_scoped("emk2_u2", "screen").value(), scratch / "dll");
    check(built.has_value(), "the screen graph's DLL builds");
    if (!built.has_value()) return print(built.diagnostics()), 1;
    std::string types;
    for (const std::string& t : gen.value().types) types += (types.empty() ? "" : ",") + t;
    std::printf("       node types: %s\n", types.c_str());
    const echo::Status hosted = es::script_host_check(built.value().dll, gen.value().types);
    check(hosted.ok(), "the screen graph passes the host check");
    if (!hosted.ok()) print(hosted.diagnostics());

    std::printf("%s\n", failures ? "SOME CHECKS FAILED" : "ALL CHECKS PASSED");
    return failures ? 1 : 0;
}
