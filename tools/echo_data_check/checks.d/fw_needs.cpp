// FW-NEEDS (design 2.0 item 13): data/objects/needs.tsv and needs.d parse against the cards exactly as the editor
// loads them, so a bad row fails the build instead of making the editor refuse the whole table at start. Every
// place-kit row must name a kit in data/kits.
#include <filesystem>
#include <string>

#include <data_check.hpp>
#include <ui/object_needs.hpp>

namespace echo::data_check {
namespace {

void check_needs(Context& ctx) {
    namespace needs = ui::needs;
    if (needs::detail::g_needs_mutant == needs::detail::NeedsMutant::DataCheckSkipped) return;
    const Result<needs::NeedsRegistry> loaded = needs::NeedsRegistry::load(ctx.data_dir);
    if (!loaded.has_value()) {
        for (const Diagnostic& d : loaded.diagnostics()) ctx.fail("objects", 0, d.code + " " + d.message);
        return;
    }
    for (const needs::NeedRule* rule : loaded.value().all()) {
        if (rule->fix != needs::FixKind::PlaceKit) continue;
        std::error_code ec;
        if (!std::filesystem::is_regular_file(ctx.data_dir / "kits" / (rule->fix_arg + ".tsv"), ec)) {
            ctx.fail("objects", 0, "OBJ.NEED." + rule->id + ": its place-kit fix names kit \"" + rule->fix_arg + "\", which data/kits does not hold");
        }
    }
}

const CheckRegistration kNeeds{"fw_needs", check_needs};

}  // namespace
}  // namespace echo::data_check
