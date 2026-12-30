// library.lists and library.favourite: the Library's starred and recently placed props, as the Props tab's star and
// its Favourites and Recent shelves show them. View state of the open project: no undo step, never in the export.
#include <string>
#include <vector>

#include <ui/controller.hpp>
#include <ui/prop_favourites.hpp>

#include "json_util.hpp"
#include "op_registry.hpp"

namespace echo::agent {
namespace {

std::string json_quoted(std::string_view text) { return Json(std::string(text)).dump(); }

std::string picks_json(std::span<const ui::LibraryPick> picks) {
    Json out = Json::array();
    for (const ui::LibraryPick& p : picks) {
        Json pick = Json::object();
        pick.set("key", id_json(KeyText(p.key.level + "/").key(HexKey(p.key.actor), IdKind::Actor).text("/").key(HexKey(p.key.model), IdKind::Model)));
        pick.set("label", p.label);
        out.push(std::move(pick));
    }
    return out.dump();
}

Result<OpResult> run_lists(OpContext& ctx, const Json&) {
    const ui::PropFavourites& lists = ui::library_lists(ctx.shell.session().project_path());
    OpResult                  result;
    result.value_json = "{\"favourites\":" + picks_json(lists.favourites()) + ",\"recent\":" + picks_json(lists.recent()) + "}";
    if (ctx.shell.session().project_path().empty()) result.warnings.push_back("the map is not saved yet: the lists are kept once it is saved as a project");
    return result;
}

Status refuse(std::string message) {
    const Result<OpResult> refused = failed("E_ARGS", std::move(message));
    return Status(std::vector<Diagnostic>(refused.diagnostics().begin(), refused.diagnostics().end()));
}

Status check_favourite(const OpContext&, const Json& args) {
    if (!args["key"].is_string() || !ui::parse_prop_key(args["key"].as_string()))
        return refuse("library.favourite: `key` is a prop's key, as library.lists returns it: <level>/<actor id>/<model id>");
    if (!args["on"].is_null() && !args["on"].is_bool()) return refuse("library.favourite: `on` is true or false");
    return Status{};
}

Result<OpResult> run_favourite(OpContext& ctx, const Json& args) {
    if (Status bad = check_favourite(ctx, args); !bad.ok()) return Result<OpResult>(std::vector<Diagnostic>(bad.diagnostics().begin(), bad.diagnostics().end()));
    const std::string text = args["key"].as_string();
    const ui::PropKey key = *ui::parse_prop_key(text);
    const bool        on = args["on"].is_null() || args["on"].as_bool();
    const std::string label = args["label"].is_string() ? args["label"].as_string() : foundation::id_name(key.model, IdKind::Model);
    const auto&       project = ctx.shell.session().project_path();
    OpResult          result;
    const bool        was = ui::library_lists(project).is_favourite(key);
    if (!ctx.dry_run) ui::set_favourite(project, key, label, on);
    result.value_json = "{\"key\":" + json_quoted(text) + ",\"favourite\":" + (on ? "true" : "false") + ",\"changed\":" + (was != on ? "true" : "false") + "}";
    return result;
}

const bool registered = [] {
    OpDef lists;
    lists.name = "library.lists";
    lists.signature = "library.lists {}";
    lists.summary = "Reads the Library's starred props (in the order starred) and the last ten placed from the Library (most recent "
                    "first), each {key, label}. Per project; changes nothing.";
    lists.schema_json = R"({"type":"object","properties":{}})";
    lists.examples = {R"({"op":"library.lists"})"};
    lists.undoable = false;
    lists.check = [](const OpContext&, const Json&) { return Status{}; };
    lists.run = run_lists;
    register_op(std::move(lists));

    OpDef favourite;
    favourite.name = "library.favourite";
    favourite.signature = "library.favourite {key, on?, label?}";
    favourite.summary = "Stars (on, the default) or unstars a prop in the Library, as its tile's star does. `key` is a key from "
                        "library.lists, or <level>/<actor id>/<model id> in 16 hex digits each. Saved with the project at once; "
                        "not an undo step.";
    favourite.schema_json = R"({"type":"object","properties":{"key":{"type":"string"},"on":{"type":"boolean"},"label":{"type":"string"}},"required":["key"]})";
    favourite.examples = {R"({"op":"library.favourite","key":"mpl_arena_a/00a1b2c3d4e5f607/1122334455667788"})",
                          R"({"op":"library.favourite","key":"mpl_arena_a/00a1b2c3d4e5f607/1122334455667788","on":false})"};
    favourite.undoable = false;
    favourite.check = check_favourite;
    favourite.run = run_favourite;
    register_op(std::move(favourite));
    return true;
}();

}  // namespace
}  // namespace echo::agent
