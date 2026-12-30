// quest_script_promote_tests <corpus> <level_names.json> [<ndk>]
// quest_script_promote_tests <corpus> <level_names.json> --places <Quest extract>
// quest_script_promote_tests <corpus> <level_names.json> --missing <Quest extract> <cache folder>
//
// An edited value of a stock script on Quest (quest_script_promote.hpp), on the arena: the Quest copy runs a graph that
// holds the new value or lacks the cut way on, and the PC map stays byte for byte what it was. With an NDK
// the headset module of that graph is built too. When that build fails, Quest runs the game's own script.
// --places: each place a user can drag on the arena and the lobby, in a script the Quest game has, is moved in that
// game's own module, and nothing else in the module changes.
// --missing: the lobby's scripts that the Quest game lacks are rebuilt when they lift and their steps exist there, and the
// report names the rest. A combat map rebuilds nothing. Needs both script compilers.
#include <echo/foundation/hex_key.hpp>
#include <echo/quest/export_context.hpp>
#include <echo/quest/missing_scripts.hpp>
#include <echo/quest/report.hpp>
#include <echo/quest/row_source.hpp>
#include <echo/quest/script_values_arm64.hpp>
#include <echo/quest/steps_script.hpp>
#include <echo/scripting/data_edges.hpp>
#include <echo/scripting/lift.hpp>
#include <echo/scripting/quest_script.hpp>
#include <echo/scripting/script_const_export.hpp>
#include <echo/scripting/script_module.hpp>
#include <echo/scripting/script_points.hpp>
#include <echo/scripting/script_rekey.hpp>
#include <echo/scripting/so_cache.hpp>
#include <echo/scripting/stock_edits.hpp>
#include <ui/controller.hpp>
#include <ui/headset_export.hpp>
#include <ui/own_script_copy.hpp>
#include <ui/quest_script_promote.hpp>
#include <ui/stock_lift_service.hpp>
#include <ui/stock_scripts.hpp>

#include <bit>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

using namespace echo;
namespace fs = std::filesystem;

namespace {

int g_failed = 0;

bool check(bool ok, const std::string& what) {
    if (!ok) ++g_failed;
    std::printf("%s  %s\n", ok ? "PASS" : "FAIL", what.c_str());
    return ok;
}

template <class T>
std::string why(const T& r) { return r.diagnostics().empty() ? std::string() : " (" + r.diagnostics().front().message + ")"; }

script::LiftFacts constants_of(const fs::path& corpus, u64 asset) {
    std::ifstream in(corpus / "StreamingScriptWin10" / foundation::HexKey(asset, foundation::kStemBin), std::ios::binary);
    auto module = script::ScriptModule::open({std::istreambuf_iterator<char>(in), {}}, "stock");
    return module.has_value() ? script::lift_constants(module.value()) : script::LiftFacts{};
}

// A Real input of a script the level runs, whose script lifts and whose value the graph holds.
std::optional<model::ScriptConstEdit> some_value_edit(const model::Document& doc, const fs::path& corpus) {
    for (const u64 asset : script::script_assets(doc)) {
        const script::StockLift lift = ui::lift_stock_script_now(corpus, asset);
        if (!lift.complete()) continue;
        const Result<script::AuthoredGraph> graph = script::parse_graph(lift.graph);
        if (!graph.has_value()) continue;
        const script::LiftFacts facts = constants_of(corpus, asset);
        for (const script::GraphNode& n : graph.value().nodes)
            for (const auto& [port, literal] : n.literals) {
                if (literal.type != script::PinType::Real) continue;
                const std::string node = "node_" + script::hex64(script::lowered_id(n).raw);
                for (const script::LiftedConstant& c : facts.constants) {
                    if (c.dst_port != port || !script::parse_local_name(c.dst_node) || script::parse_local_name(c.dst_node)->node != script::lowered_id(n)) continue;
                    auto edit = script::script_const_edit(facts, asset, c.dst_node, port, std::bit_cast<u32>(7.25f));
                    if (edit.has_value()) return edit.value();
                }
            }
    }
    return std::nullopt;
}

bool same_map(const ui::BuiltMap& a, const ui::BuiltMap& b) {
    return std::ranges::equal(a.package.bytes(), b.package.bytes()) &&
           std::ranges::equal(a.scripts, b.scripts, [](const CompiledScript& x, const CompiledScript& y) { return x.asset == y.asset && x.dll == y.dll && x.program == y.program; });
}

// As an export builds its Quest half.
ui::ExportOptions compiled(ui::ExportOptions options) {
    options.compiled_scripts = true;
    return options;
}

void moved_places(const char* level, std::size_t expected, const fs::path& corpus, const char* names, const fs::path& quest_extract) {
    ui::EditorController c;
    (void)c.session().add_level_roster(names);
    c.session().set_corpus(corpus);
    if (!check(c.open_stock_level(corpus, level).ok(), std::string(level) + " opens")) return;
    quest::QuestExportContext game{};
    game.pc = quest::extract_row_source(corpus, platform::Platform::Win10).value();
    game.quest = quest::extract_row_source(quest_extract, platform::Platform::Android).value();
    constexpr u64 kPcScript = 0x06EACE9F64204FD0ull;
    const u64     android = *platform::retype(kPcScript, platform::Platform::Android);

    ui::ExportSnapshot copy = ui::snapshot_for_export(c.session());
    std::vector<u64>   scripts;
    std::size_t        places = 0;
    for (const u64 asset : script::script_assets(copy.document)) {
        if (!game.pc->has(kPcScript, asset) || !game.quest->has(android, asset)) continue;
        const auto              module = script::ScriptModule::open(game.pc->read(kPcScript, asset).value(), "stock");
        const script::LiftFacts facts = script::lift_constants(module.value());
        for (const script::ScriptPoint& p : script::script_points(facts, module.value().dll())) {
            if (!p.why_not.empty() || !script::is_location_point(facts, p)) continue;
            auto edits = script::script_point_edits(facts, asset, p, {p.value.x, p.value.y + 2.25f, p.value.z});
            if (!check(edits.has_value(), "the PC script takes the value")) continue;
            copy.document.script_const_edits.insert(copy.document.script_const_edits.end(), edits.value().begin(), edits.value().end());
            if (scripts.empty() || scripts.back() != asset) scripts.push_back(asset);
            ++places;
        }
    }
    check(places == expected, std::to_string(places) + " places can be dragged in scripts Quest has");
    const std::vector<model::ScriptConstEdit> all = copy.document.script_const_edits;

    ui::ExportOptions options;
    options.map_name = "s4_moved";
    const ui::QuestCopyBuild assemble = [](const ui::ExportSnapshot& s, const ui::ExportOptions& o, const ui::ScriptProvider& compile) {
        return ui::build_map_file(s, compiled(o), "test", compile);
    };
    quest::ConversionReport    report;
    const Result<ui::BuiltMap> built = ui::build_quest_copy(copy, options, {}, {options.map_name, {}, {}, nullptr, &game}, assemble, report);
    if (!check(built.has_value(), "the Quest copy builds" + why(built))) return;
    check(report.entries().empty() && copy.document.script_const_edits.size() == all.size(), "no value is left on PC");

    ScriptStageInput stage;
    stage.document = &copy.document;
    stage.map_name = options.map_name;
    quest::QuestScriptOptions step;
    step.stage = &stage;
    const auto modules = quest::build_quest_scripts(built.value().scripts, script::GraphStore{}, game, step, report);
    if (!check(modules.has_value(), "the Quest script step runs" + why(modules))) return;
    for (const quest::ConversionEntry& e : report.entries()) std::printf("      %s %s (%s)\n", e.rule.c_str(), e.original.c_str(), e.reason.c_str());
    for (const u64 asset : scripts) {
        std::vector<model::ScriptConstEdit> edits;
        std::ranges::copy_if(all, std::back_inserter(edits), [&](const model::ScriptConstEdit& e) { return e.asset == asset; });
        const auto ships = std::ranges::find_if(built.value().scripts, [&](const CompiledScript& s) { return s.origin.source_asset == asset; });
        const auto made = std::ranges::find_if(modules.value(), [&](const quest::QuestScriptModule& m) { return ships != built.value().scripts.end() && m.asset == ships->asset; });
        if (!check(made != modules.value().end(), "the changed script ships for Quest")) continue;
        const auto stock = script::unwrap_quest_script(game.quest->read(android, asset).value(), "stock"), moved = script::unwrap_quest_script(made->resource, "moved");
        const auto points = quest::point_changes(game.pc->read(kPcScript, asset).value(), edits, "stock");
        check(quest::check_moved_points_arm64(stock.value().elf, moved.value().elf, points.value(), "moved").ok(), "it differs from the Quest game's script in the moved places only");
    }
}

// A way on cut in the first script of the level that takes it: the Quest copy's graph is the lifted one with that change.
void cut_step(const ui::ExportSnapshot& unchanged, const fs::path& corpus, const ui::ExportOptions& options, const ui::QuestCopyBuild& assemble) {
    const script::NodeCatalog& catalog = *ui::script_catalog(nullptr);
    for (const u64 asset : script::script_assets(unchanged.document)) {
        const script::StockLift lift = ui::lift_stock_script_now(corpus, asset);
        if (!lift.complete()) continue;
        std::ifstream                      in(corpus / "StreamingScriptWin10" / foundation::HexKey(asset, foundation::kStemBin), std::ios::binary);
        const Result<script::ScriptModule> module = script::ScriptModule::open({std::istreambuf_iterator<char>(in), {}}, "stock");
        script::LiftFacts                  facts;
        facts.asset = script::hex64(asset);
        if (!module.has_value() || !script::lift_next_node(module.value(), facts).ok()) continue;
        for (const script::LiftedExitEntry& row : facts.exit_table) {
            const script::StockEdit edit{script::StockEditKind::DisableBranch, row.from, row.pin_key, 0};
            script::AuthoredGraph   wanted = script::parse_graph(lift.graph).value();
            if (!ui::carry_small_edits(wanted, catalog, {}, std::span(&edit, 1)).empty()) continue;
            std::printf("      a step of %s\n", ui::script_display_name(asset).c_str());
            ui::ExportSnapshot copy = unchanged;
            copy.document.stock_graph_edits.push_back({asset, script::stored_stock_edits(std::span(&edit, 1))});
            quest::ConversionReport    report;
            const Result<ui::BuiltMap> built = ui::build_quest_copy(copy, options, {}, {"s3_arena", {}, {}}, assemble, report);
            if (!check(built.has_value(), "the Quest copy builds with a cut step" + why(built))) return;
            const auto promoted = std::ranges::find_if(built.value().scripts, [&](const CompiledScript& s) { return ui::stock_graph_asset(s.graph) == asset; });
            const auto graph = promoted != built.value().scripts.end() ? copy.graphs->get(promoted->graph) : nullptr;
            const script::AuthoredGraph before = script::parse_graph(lift.graph).value();
            check(graph && graph->links.size() == wanted.links.size() && wanted.links.size() < before.links.size(),
                  "the Quest copy runs the script without that way on");
            check(report.entries().empty() && !ui::has_script_edits(copy.document), "no step was left behind");
            return;
        }
    }
    check(false, "a script of the arena takes a cut step");
}

}  // namespace

void missing_scripts(const fs::path& corpus, const char* names, const quest::QuestExportContext& game) {
    ui::EditorController c;
    (void)c.session().add_level_roster(names);
    c.session().set_corpus(corpus);
    if (const Status opened = c.open_stock_level(corpus, "mpl_lobby_b2"); !check(opened.ok(), "the lobby opens" + why(opened))) return;

    ui::ExportSnapshot     copy = ui::snapshot_for_export(c.session());
    const std::vector<u64> before = quest::scripts_missing_on_quest(script::script_assets(copy.document), game);
    const std::vector<u64> rebuildable = ui::rebuildable_missing_scripts(copy.document, corpus, game, {});
    std::printf("      %zu missing, %zu can be rebuilt\n", before.size(), rebuildable.size());
    check(before.size() == 2 && !rebuildable.empty(), "the lobby runs two scripts the Quest game lacks, and one or more can be rebuilt");

    ui::ExportOptions options;
    options.map_name = "s6_lobby";
    const ui::QuestCopyBuild assemble = [](const ui::ExportSnapshot& s, const ui::ExportOptions& o, const ui::ScriptProvider& scripts) {
        return ui::build_map_file(s, compiled(o), "test", scripts);
    };
    quest::ConversionReport    report;
    const Result<ui::BuiltMap> built = ui::build_quest_copy(copy, options, {}, {"s6_lobby", {}, {}, nullptr, &game}, assemble, report);
    if (!check(built.has_value(), "the Quest copy builds" + why(built))) return;
    const std::vector<u64> after = quest::scripts_missing_on_quest(script::script_assets(copy.document), game);
    const auto             graphs = std::ranges::count_if(built.value().scripts, [](const CompiledScript& s) { return ui::stock_graph_asset(s.graph).has_value(); });
    std::printf("      %zu still missing, %td rebuilt\n", after.size(), graphs);
    check(graphs > 0 && after.size() + static_cast<std::size_t>(graphs) == before.size(), "each one is rebuilt or stays for the report");
    check(report.entries().empty(), "a script the map never changed gives no line about changes");
    check(quest::report_missing_scripts(script::script_assets(copy.document), game, "s6_lobby", report).ok(), "the report takes the lines");
    for (const quest::ConversionEntry& e : report.entries()) std::printf("      %s\n", quest::render_entry(e).c_str());
}

void combat_map(const fs::path& corpus, const char* names, const quest::QuestExportContext& game) {
    ui::EditorController combat;
    (void)combat.session().add_level_roster(names);
    combat.session().set_corpus(corpus);
    if (!check(combat.open_stock_level(corpus, "mpl_combat_dyson").ok(), "Dyson opens")) return;
    quest::ConversionReport said;
    check(ui::rebuildable_missing_scripts(combat.document(), corpus, game, {}).empty() &&
              quest::report_missing_scripts(script::script_assets(combat.document()), game, "s6_dyson", said).ok(),
          "a combat map waits for no rebuild");
    said.assign_ids();
    check(!said.entries().empty() && said.entries().front().rule == "QS.F4.COMBAT_WALK_ONLY", "its report starts with what can't be played");
}

// With copies of its rooms, a lobby in its own level's place was refused after the whole export.
void lobby_rooms() {
    ui::JobRequest    request;
    ui::ExportOptions options;
    options.level_renames = {{"mpl_lobby_b2", "my_lobby"}, {"mpl_lobby_b_arena", "my_lobby_arena"}};
    request.quest_headset_test_pack = true;
    request.quest_replace_level = "mpl_lobby_b2_lowspec";
    check(ui::plays_in_stock_rooms(request, options, "mpl_lobby_b2"), "a map in its own level's place uses the game's rooms");
    request.quest_replace_level.reset();
    check(!ui::plays_in_stock_rooms(request, options, "mpl_lobby_b2"), "a map under its own name brings copies of them");
}

int main(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);   // a crash keeps the lines before it
    lobby_rooms();
    if (argc == 6 && std::string_view(argv[3]) == "--missing") {
        const auto game = quest::load_quest_export_context({argv[4], fs::path(argv[1]).parent_path(), argv[5]});
        if (check(game.has_value(), "the Quest game's files are read")) {
            missing_scripts(argv[1], argv[2], *game.value());
            combat_map(argv[1], argv[2], *game.value());
        }
        std::printf("%d failed\n", g_failed);
        return g_failed == 0 ? 0 : 1;
    }
    if (argc == 5 && std::string_view(argv[3]) == "--places") {
        moved_places("mpl_arena_a", 2, argv[1], argv[2], argv[4]);
        moved_places("mpl_lobby_b2", 1, argv[1], argv[2], argv[4]);
        std::printf("%d failed\n", g_failed);
        return g_failed == 0 ? 0 : 1;
    }
    if (argc < 3) return std::printf("usage: quest_script_promote_tests <corpus> <level_names.json>\n"), 2;
    const fs::path       corpus = argv[1];
    ui::EditorController c;
    (void)c.session().add_level_roster(argv[2]);
    c.session().set_corpus(corpus);
    const Status opened = c.open_stock_level(corpus, "mpl_arena_a");
    if (!check(opened.ok(), "the arena opens" + why(opened))) return 1;

    ui::ExportSnapshot snapshot = ui::snapshot_for_export(c.session());
    const auto         edit = some_value_edit(snapshot.document, corpus);
    if (!check(edit.has_value(), "the arena runs a script with a value to change")) return 1;
    std::printf("      %s of %s\n", edit->port.c_str(), ui::script_display_name(edit->asset).c_str());
    snapshot.document.script_const_edits.push_back(*edit);

    ui::ExportOptions options;
    options.map_name = "s3_arena";
    const Result<ui::BuiltMap> pc = ui::build_map_file(snapshot, options, "test");
    if (!check(pc.has_value(), "the PC map builds with the value patched" + why(pc))) return 1;

    const ui::QuestCopyBuild assemble = [](const ui::ExportSnapshot& s, const ui::ExportOptions& o, const ui::ScriptProvider& scripts) {
        return ui::build_map_file(s, compiled(o), "test", scripts);
    };
    cut_step(ui::snapshot_for_export(c.session()), corpus, options, assemble);

    ui::ExportSnapshot         copy = snapshot;
    quest::ConversionReport    report;
    const Result<ui::BuiltMap> quest = ui::build_quest_copy(copy, options, {}, {"s3_arena", {}, {}}, assemble, report);
    if (!check(quest.has_value(), "the Quest copy builds" + why(quest))) return 1;
    for (const quest::ConversionEntry& e : report.entries()) std::printf("      %s: %s (%s)\n", e.rule.c_str(), e.replacement.c_str(), e.reason.c_str());

    const auto graph = [&]() -> std::shared_ptr<const script::AuthoredGraph> {
        for (const CompiledScript& s : quest.value().scripts)
            if (ui::stock_graph_asset(s.graph) == edit->asset) return copy.graphs->get(s.graph);
        return nullptr;
    }();
    const bool holds = graph && std::ranges::any_of(graph->nodes, [&](const script::GraphNode& n) {
        const auto value = n.literals.find(edit->port);
        return value != n.literals.end() && value->second.bits == edit->new_bits;
    });
    check(holds, "the Quest copy runs the script as a graph that holds the new value");
    check(report.entries().empty() && !ui::has_script_edits(copy.document), "nothing was left behind");

    if (argc > 3) {
        const auto promoted = std::ranges::find_if(quest.value().scripts, [&](const CompiledScript& s) { return ui::stock_graph_asset(s.graph) == edit->asset; });
        if (check(promoted != quest.value().scripts.end(), "the promoted script is in the Quest copy")) {
            ScriptStageInput stage;
            stage.document = &copy.document;
            stage.graphs = copy.graphs.get();
            stage.catalog = ui::script_catalog(nullptr);
            stage.map_name = options.map_name;
            const quest::QuestExportContext no_quest_data{};
            quest::QuestScriptOptions       with_ndk;
            with_ndk.ndk_root = argv[3];
            with_ndk.stage = &stage;
            quest::ConversionReport built;
            const auto modules = quest::build_quest_scripts(std::span(&*promoted, 1), *copy.graphs, no_quest_data, with_ndk, built);
            for (const quest::ConversionEntry& e : built.entries()) std::printf("      %s (%s)\n", e.rule.c_str(), e.reason.c_str());
            check(modules.has_value() && modules.value().size() == 1, "the headset module of the changed script builds" + why(modules));
        }
    }

    const Result<ui::BuiltMap> again = ui::build_map_file(snapshot, options, "test");
    check(again.has_value() && same_map(pc.value(), again.value()) && ui::has_script_edits(snapshot.document),
          "the PC map is byte for byte the same after the Quest half ran, and keeps its own patch");

    // An NDK whose compiler is another program: it is found, and every compile fails.
    const fs::path broken_ndk = fs::temp_directory_path() / "quest_script_promote_ndk";
    const fs::path bin = broken_ndk / "toolchains/llvm/prebuilt/windows-x86_64/bin";
    fs::create_directories(bin);
    fs::copy_file("C:/Windows/System32/where.exe", bin / "clang++.exe", fs::copy_options::overwrite_existing);
    std::ofstream(broken_ndk / "source.properties") << "Pkg.Revision = 99.0.0\n";

    {
        script::ScriptSoCache late({fs::temp_directory_path() / "quest_script_promote_late", 1u << 20, [](const script::ScriptSoKey& key, std::string_view, const fs::path&) -> Result<fs::path> {
                                        return std::vector{Diagnostic{Severity::Blocking, std::string(script::kScriptTimedOut), "too slow", key.asset.name, {}}};
                                    }});
        ui::ExportSnapshot      slow = snapshot;
        quest::ConversionReport said;
        ui::QuestCopyTarget     target{"s3_arena", broken_ndk, {}};
        target.cache = &late;
        const Result<ui::BuiltMap> made = ui::build_quest_copy(slow, options, {}, target, assemble, said);
        check(made.has_value() && said.entries().size() == 1 && said.entries().front().rule == "QS.F4.SCRIPT_TIMED_OUT" && said.entries().front().name == edit->asset,
              "a game script whose build ran out of time is reported as that, not as PC only" + why(made));
        for (const quest::ConversionEntry& e : said.entries()) std::printf("      %s\n", quest::render_entry(e).c_str());
        fs::remove_all(late.root());
    }

    ui::ExportSnapshot         unbuilt = snapshot;
    quest::ConversionReport    fell_back;
    const Result<ui::BuiltMap> own = ui::build_quest_copy(unbuilt, options, {}, {"s3_arena", broken_ndk, {}}, assemble, fell_back);
    fs::remove_all(broken_ndk);
    if (check(own.has_value(), "the Quest copy builds when the Android compile fails" + why(own))) {
        for (const quest::ConversionEntry& e : fell_back.entries()) std::printf("      %s: %s (%s)\n", e.rule.c_str(), e.replacement.c_str(), e.reason.c_str());
        check(std::ranges::count(script::script_assets(unbuilt.document), edit->asset) == 1 &&
                  std::ranges::none_of(own.value().scripts, [&](const CompiledScript& s) { return ui::stock_graph_asset(s.graph) == edit->asset; }),
              "the level runs the game's own script again");
        check(fell_back.entries().size() == 1 && fell_back.entries().front().rule == "QS.F4.EDIT_PC_ONLY" && fell_back.entries().front().name == edit->asset,
              "the report says the changed value is not on Quest");
    }
    std::printf("%d failed\n", g_failed);
    return g_failed == 0 ? 0 : 1;
}
