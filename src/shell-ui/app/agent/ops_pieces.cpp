// The user's own pieces (Library > Mine): piece.place puts one in the map as its tile does. piece.save and piece.delete
// change the user's folder of pieces, outside the project, so the user is asked first.
#include <algorithm>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include <ui/assistant_ask.hpp>
#include <ui/controller.hpp>
#include <ui/own_piece.hpp>

#include "json_util.hpp"
#include "op_registry.hpp"
#include "texture_files.hpp"

namespace echo::agent {
namespace {

Result<ui::SavedPiece> named_piece(const Json& args, const std::string& op) {
    if (!args["title"].is_string() || args["title"].as_string().empty()) {
        return Result<ui::SavedPiece>(std::vector<Diagnostic>{agent_error("E_ARGS", op + R"(: `title` is a piece's title, as {"k":"own_pieces"} lists it)")});
    }
    const std::string                 title = args["title"].as_string();
    const std::vector<ui::SavedPiece> pieces = ui::own_pieces();
    const auto                        piece = std::ranges::find(pieces, title, &ui::SavedPiece::title);
    if (piece == pieces.end()) {
        return Result<ui::SavedPiece>(std::vector<Diagnostic>{agent_error("E_NOT_FOUND", op + ": the user has no piece called \"" + title + R"("; {"k":"own_pieces"} lists them)")});
    }
    return *piece;
}

Result<OpResult> ask_user(OpContext& ctx, ui::AssistantAsk ask) {
    OpResult result;
    result.value_json = R"({"asked":true,"awaiting":"the user"})";
    result.warnings.push_back(R"(nothing has changed yet: the editor is asking the user; {"k":"asked"} says how it went)");
    if (!ctx.dry_run && !ui::post_assistant_ask(std::move(ask))) return failed("E_BUSY", "another question is still waiting for the user's answer");
    return result;
}

Result<OpResult> run_save(OpContext& ctx, const Json& args) {
    if (!args["title"].is_string() || args["title"].as_string().empty()) return failed("E_ARGS", "piece.save: `title` is the new piece's name");
    const std::string title = args["title"].as_string();
    const std::vector<ui::SavedPiece> kept = ui::own_pieces();
    if (std::ranges::find(kept, title, &ui::SavedPiece::title) != kept.end()) return failed("E_ARGS", "piece.save: the user already has a piece called \"" + title + "\"");

    const auto&          selected = ctx.shell.selection();
    std::vector<ActorId> actors(selected.actors().begin(), selected.actors().end());
    std::vector<LightId> lights(selected.lights().begin(), selected.lights().end());
    if (!targets_of(args).is_null()) {
        const Result<std::vector<std::string>> targets = resolve_targets(ctx, targets_of(args));
        if (!targets.ok()) return failed_from(targets);
        Result<std::vector<ActorId>> named = live_actors(ctx, targets.value());
        if (!named.ok()) return failed_from(named);
        actors = std::move(named.value());
        lights.clear();
    }
    if (actors.empty() && lights.empty()) return failed("E_ARGS", "piece.save: `ids` names the objects, or select some first");

    const auto  piece = std::make_shared<const ui::OwnPiece>(ui::take_piece(ctx.shell, actors, lights));
    std::string text = "Save \"" + title + "\" as one of your own pieces? It is kept on this PC, for all your maps.";
    if (!piece->left_out.empty()) text += "\n\nIt is saved without:";
    for (const std::string& left_out : piece->left_out) text += "\n" + left_out;
    Result<OpResult> asked = ask_user(ctx, {"piece.save", std::move(text), false, nullptr,
                                            [piece, title](shell::Shell&) { return ui::save_own_piece_as(*piece, title); }});
    if (asked.ok() && !piece->left_out.empty()) {
        for (const std::string& left_out : piece->left_out) asked.value().warnings.push_back("a piece can't hold " + left_out);
    }
    return asked;
}

Result<OpResult> run_delete(OpContext& ctx, const Json& args) {
    const Result<ui::SavedPiece> piece = named_piece(args, "piece.delete");
    if (!piece.ok()) return failed_from(piece);
    return ask_user(ctx, {"piece.delete", "Delete your own piece \"" + piece.value().title + "\"? Maps that use it keep their objects. This can't be undone.", true, nullptr,
                          [piece = piece.value()](shell::Shell&) { return ui::delete_own_piece(piece); }});
}

Result<OpResult> run_place(OpContext& ctx, const Json& args) {
    const Result<ui::SavedPiece> saved = named_piece(args, "piece.place");
    if (!saved.ok()) return failed_from(saved);
    std::optional<Vec3> at;
    if (!args["at"].is_null() && !read_vec3(args["at"], at.emplace())) return failed("E_ARGS", "piece.place: `at` is [x,y,z] in metres");
    const Result<ui::OwnPiece> piece = ui::read_piece(saved.value().folder);
    if (!piece.ok()) return failed_from(piece);

    std::set<ActorId> before;
    for (const model::Actor& actor : ctx.shell.document().actors) before.insert(actor.id);
    const Status placed = ctx.shell.place_piece(piece.value(), at, "Place " + saved.value().title);
    OpResult     result;
    for (const model::Actor& actor : ctx.shell.document().actors) {
        if (!before.contains(actor.id)) result.added.push_back(handle_of(actor));
    }
    return settle(placed, std::move(result));
}

Result<std::string> read_pieces(const ReadContext&, const Json&) {
    if (const Status may = user_says_yes("own_pieces", "Let the assistant see the names of your own pieces?", {}, false); !may.ok()) {
        return Result<std::string>(std::vector<Diagnostic>(may.diagnostics().begin(), may.diagnostics().end()));
    }
    Json titles = Json::array();
    for (const ui::SavedPiece& piece : ui::own_pieces()) titles.push(Json(piece.title));
    Json out = Json::object();
    out.set("pieces", std::move(titles));
    return out.dump();
}

Result<std::string> read_asked(const ReadContext&, const Json&) {
    const ui::AssistantAsked& last = ui::assistant_asks().last;
    Json out = Json::object();
    out.set("asked", last.what);
    out.set("state", last.state.empty() ? std::string("none") : last.state);
    if (!last.message.empty()) out.set("message", last.message);
    if (ui::headset_hooks().now) {
        const ui::HeadsetNow now = ui::headset_hooks().now();
        Json headset = Json::object();
        headset.set("tools_ready", now.tools_ready);
        headset.set("working", now.working);
        headset.set("message", now.message);
        out.set("headset", std::move(headset));
    }
    return out.dump();
}

Result<OpResult> run_headset(OpContext& ctx, const Json& args) {
    const std::string action = args["action"].is_string() ? args["action"].as_string() : std::string();
    ui::HeadsetAction what{};
    std::string       text;
    if (action == "install") {
        what = ui::HeadsetAction::Install;
        text = "Put the open map on the connected Quest headset? It is exported first, and the headset's game loads it ";
    } else if (action == "restore") {
        what = ui::HeadsetAction::Restore;
        text = "Take your map off the connected Quest headset? It has the original game again after that.";
    } else if (action == "get_game_data") {
        what = ui::HeadsetAction::GetGameData;
        text = "Copy the game data from the connected Quest headset to this PC?";
    } else {
        return failed("E_ARGS", "quest.headset: `action` is install, restore or get_game_data");
    }
    std::optional<std::string> level;
    if (what == ui::HeadsetAction::Install) {
        if (!args["level"].is_null() && !args["level"].is_string()) return failed("E_ARGS", "quest.headset: `level` is a Quest level's name, or \"\" for the map's own");
        if (args["level"].is_string() && !args["level"].as_string().empty()) level = args["level"].as_string();
    }
    const ui::HeadsetHooks& hooks = ui::headset_hooks();
    if (what == ui::HeadsetAction::Install && hooks.level_name)
        text += level ? "in place of " + hooks.level_name(*level) + ", until you take it off." : std::string("only when a server asks for it by name.");
    if (!hooks.start || !hooks.now) return failed("E_NOT_IMPLEMENTED", "quest.headset: this build has no Quest headset window");
    if (!hooks.now().tools_ready) return failed("E_NEEDS_USER", "quest.headset: the user first sets up Google's platform tools in Settings > Game > Quest headset, and accepts Google's terms there");
    if (hooks.now().working) return failed("E_BUSY", "quest.headset: the headset window is still working; {\"k\":\"asked\"} says on what");
    return ask_user(ctx, {"quest.headset", std::move(text), what != ui::HeadsetAction::GetGameData, hooks.map_mark,
                          [start = hooks.start, what, level](shell::Shell& s) { return start(s, what, level); }});
}

void add_op(std::string name, std::string signature, std::string summary, std::string example, Result<OpResult> (*run)(OpContext&, const Json&), bool asks) {
    OpDef op;
    op.name = std::move(name);
    op.signature = std::move(signature);
    op.summary = std::move(summary);
    op.examples = {std::move(example)};
    op.undoable = !asks;
    op.batchable = !asks;
    op.run = run;
    register_op(std::move(op));
}

const bool registered = [] {
    add_op("piece.place", "piece.place {title, at?}", "Places one of the user's own pieces (Library > Mine) with its scripts, sounds and materials; one undo step. "
           "Without `at` it goes where it was saved from.", R"({"op":"piece.place","title":"Goal corner","at":[0,0,4]})", run_place, false);
    add_op("piece.save", "piece.save {title, id|ids?}", "Asks the user to save the objects (default: the selection) as one of their own pieces, as Save as my own piece does.",
           R"({"op":"piece.save","title":"Goal corner","ids":["<handle>"]})", run_save, true);
    add_op("piece.delete", "piece.delete {title}", "Asks the user to delete one of their own pieces from this PC. Objects placed from it stay.",
           R"({"op":"piece.delete","title":"Goal corner"})", run_delete, true);
    add_op("quest.headset", "quest.headset {action, level?}", "Asks the user to run what the Quest headset window does: install (exports the open map and puts it on the headset, in place of "
           "`level`, or under its own name), restore (the original game) or get_game_data.",
           R"({"op":"quest.headset","action":"install","level":"mpl_arena_a_lowspec"})", run_headset, true);

    ReadKindDef pieces;
    pieces.kind = "own_pieces";
    pieces.signature = "own_pieces {}";
    pieces.summary = "The titles of the user's own pieces (Library > Mine), for piece.place and piece.delete. The user is asked first.";
    pieces.examples = {R"({"k":"own_pieces"})"};
    pieces.main_thread = true;
    pieces.run = read_pieces;
    register_read_kind(std::move(pieces));

    ReadKindDef asked;
    asked.kind = "asked";
    asked.signature = "asked {}";
    asked.summary = "How the last question to the user went: waiting, denied, done or failed with why (after done, an op refused with E_NEEDS_USER is sent again); and what the Quest headset window is doing.";
    asked.examples = {R"({"k":"asked"})"};
    asked.main_thread = true;
    asked.run = read_asked;
    register_read_kind(std::move(asked));
    return true;
}();

}  // namespace
}  // namespace echo::agent
