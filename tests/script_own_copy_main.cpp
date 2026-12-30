// script_own_copy_tests <corpus> [asset]: "Make my own copy" of each game script of the Arena, or of one. An unchanged copy has no problem the game's script hasn't, and its values have the names the read-only view shows.
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include <echo/persistence/stock_scripts.hpp>
#include <echo/scripting/flow_facts.hpp>
#include <echo/scripting/graph_commands.hpp>
#include <echo/scripting/script_module.hpp>
#include <echo/scripting/script_schema.hpp>
#include <echo/scripting/stock_lift.hpp>
#include <ui/controller.hpp>
#include <ui/graph_check.hpp>
#include <ui/map_builder.hpp>
#include <ui/own_script_copy.hpp>
#include <ui/stock_scripts.hpp>

using namespace echo;
namespace fs = std::filesystem;

namespace {

int g_failures = 0;

void check(bool ok, const std::string& what) {
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what.c_str());
    if (!ok) ++g_failures;
}

std::vector<u8> read_bytes(const fs::path& file) {
    std::ifstream in(file, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

void copy_of(ui::EditorController& c, const fs::path& corpus, u64 asset) {
    char file[32];
    std::snprintf(file, sizeof file, "0x%016llX.bin", static_cast<unsigned long long>(asset));
    const std::vector<u8> bytes = read_bytes(corpus / "StreamingScriptWin10" / file);
    // the names, as script_defaults.cpp reads them
    if (const auto module = script::ScriptModule::open(std::vector<u8>(bytes), script::hex64(asset)); module.has_value())
        script::publish_schema(script::schema_from_module(asset, script::lift_variables(module.value())));
    const script::NodeCatalog& catalog = *ui::script_catalog();
    const script::StockLift    lift = script::lift_stock_script(bytes, asset, catalog, true);
    const std::string          title = ui::script_level_title(c, asset);
    if (!lift.complete()) {
        std::printf("     %s: not openable\n", title.c_str());
        return;
    }
    const std::shared_ptr<script::GraphStore>& store = c.session().graphs();
    const std::string name = "copy_" + std::string(file + 2, 16);
    Result<persist::AuthoredCommand> made = ui::own_copy_of_stock_script(c.document(), store, asset, c.session().export_map_name(), name, lift.graph);
    if (!made.has_value()) {
        const std::string& why = made.diagnostics().front().message;
        return check(why.find("runs this script twice") != std::string::npos || why.find("which no node reads or writes") != std::string::npos, title + ": no copy: " + why);
    }
    if (!c.submit_command(std::move(made.value()), "copy").ok()) return check(false, title + ": the copy is refused");
    const std::shared_ptr<const script::AuthoredGraph> graph = store->get(name);

    const ui::GraphCheck found = ui::check_graph(*graph, catalog, c.document(), name, nullptr, false);
    check(found.issues.empty(), title + ": an unchanged copy has no problems" + (found.issues.empty() ? "" : ", but: " + found.issues.front().message));
    std::set<std::string> names;
    std::string           unnamed;
    for (const script::GraphVariable& v : graph->variables) {
        names.insert(v.name);
        if (ui::is_made_up_name(v.name)) unnamed = v.name;
    }
    check(unnamed.empty(), title + ": every value has a readable name" + (unnamed.empty() ? "" : ", but: " + unnamed));
    const Result<script::AuthoredGraph> stock = script::parse_graph(lift.graph);
    std::set<u64>                       before, after;
    for (const script::GraphVariable& v : stock.value().variables) before.insert(v.hash != 0 ? v.hash : static_cast<u64>(rad_hash(v.name)));
    for (const script::GraphVariable& v : graph->variables) after.insert(v.hash != 0 ? v.hash : static_cast<u64>(rad_hash(v.name)));
    check(std::ranges::includes(after, before), title + ": the game still finds each value by its key");
    std::string all;
    for (const std::string& n : names) all += " " + n;
    std::printf("     values:%s\n", all.c_str());
    check(c.undo() && store->get(name) == nullptr, title + ": one undo takes the copy away");
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::printf("usage: script_own_copy_tests <corpus> [asset]\n");
        return 2;
    }
    const fs::path corpus = argv[1], source = ECHO_SOURCE_DIR;
    const std::string level = "mpl_arena_a", wanted = argc > 2 ? argv[2] : "";
    ui::EditorController c;
    ui::HeadlessOptions  options;
    options.corpus = corpus;
    options.level = level;
    options.roster = source / "registry" / "level_roster.tsv";
    options.symbol_pool = source / "recon" / "name_recovery" / "symbol_pool.txt";
    options.level_names = source / "recon" / "name_recovery" / "level_names.json";
    ui::load_headless_sources(c.session(), options);
    if (!c.open_stock_level(corpus, level).ok() || ui::script_catalog() == nullptr) {
        std::printf("FAIL the Arena or the step list doesn't open\n");
        return 1;
    }
    std::set<u64> assets;
    for (const persist::ScriptRow& row : persist::script_rows(c.document())) assets.insert(row.asset);
    int copied = 0;
    for (const u64 asset : assets) {
        if (wanted.empty() || asset == std::strtoull(wanted.c_str(), nullptr, 16)) {
            copy_of(c, corpus, asset);
            ++copied;
        }
    }
    check(copied > 0, std::to_string(copied) + " scripts copied");
    std::printf("script_own_copy_tests: %s (%d failures)\n", g_failures == 0 ? "PASS" : "FAIL", g_failures);
    return g_failures == 0 ? 0 : 1;
}
