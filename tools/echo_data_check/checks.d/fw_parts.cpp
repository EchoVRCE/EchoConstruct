// FW-PARTS (design 3.12, J6 routes 4 and 5): presets and mode templates are shipped data, so the build is their part
// gate. A preset `part` row or a listed mode template that the gate rule gates and whose evidence is not V fails here.
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

#include <data_check.hpp>
#include <echo/scripting/graph_commands.hpp>
#include <echo/scripting/graph_starters.hpp>
#include <ui/evidence_gate.hpp>
#include <ui/gamemode_view.hpp>

namespace echo::data_check {
namespace {

void check_parts(Context& ctx) {
    namespace ev = ui::evidence;
    if (const Status loaded = ev::load_features(ctx.data_dir); !loaded.ok()) {
        for (const Diagnostic& d : loaded.diagnostics()) ctx.fail("evidence/features.tsv", 0, d.code + " " + d.message);
        return;
    }
    // The build checks <bld>/data, whose catalogue ships at <bld>/script; tests check the source tree's data/.
    const std::filesystem::path shipped_script = ctx.data_dir.parent_path() / "script";
    const bool shipped_layout = std::filesystem::is_directory(shipped_script / "catalog");
    const auto catalog = shipped_layout
        ? script::NodeCatalog::load(shipped_script / "catalog", shipped_script / "script_exit_pins.tsv")
        : script::NodeCatalog::load(ctx.data_dir.parent_path() / "tools" / "script-harness" / "catalog",
                                    ctx.data_dir / "script_exit_pins.tsv");
    if (!catalog.has_value()) {
        ctx.fail("templates/graphs/patterns.tsv", 0, "the node catalogue did not load, so the presets' parts cannot be checked");
        return;
    }
    const Result<script::StarterLibrary> library = script::load_starters(ctx.data_dir / "templates" / "graphs", catalog.value());
    if (!library.has_value()) {
        for (const Diagnostic& d : library.diagnostics()) ctx.fail("templates/graphs", 0, d.code + " " + d.message);
        return;
    }
    std::ifstream in(ctx.data_dir / "modes" / "gamemodes.tsv", std::ios::binary);
    if (!in) {
        ctx.fail("modes/gamemodes.tsv", 0, "cannot be read");
        return;
    }
    const std::string presets((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    for (const std::string& line : ui::gamemode::gated_shipped_parts(presets, library.value())) ctx.fail("modes/gamemodes.tsv", 0, line);
}

const CheckRegistration kParts{"fw_parts", check_parts};

}  // namespace
}  // namespace echo::data_check
