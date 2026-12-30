// A starter's steps (ui::MapTemplate::ops): data/templates/starters/<key>.ops.json, run through the agent's own
// batch engine, so a starter is made of the same ops the assistant and the GUI use. The file holds
// {"label", "steps":[{"say": what the step makes, "op": an ec_edit op}]}.
#include <chrono>
#include <fstream>
#include <iterator>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <echo/foundation/primitives.hpp>
#include <echo/mcp/main_queue.hpp>
#include <ui/map_templates.hpp>
#include <ui/screen_edits.hpp>

#include "agent/bridge.hpp"
#include "agent/op_registry.hpp"
#include "agent/tools.hpp"
#include "editors/canvas_editor.hpp"

namespace echo::shell {
namespace {

using mcp::Json;

// "$door.added[0]" -> "door": the batch-local name a value refers to.
std::string ref_name(std::string_view value) {
    value.remove_prefix(1);
    return std::string(value.substr(0, value.find_first_of(".[")));
}

void collect_refs(const Json& value, std::vector<std::string>& out) {
    if (value.is_string()) {
        if (value.as_string().size() > 1 && value.as_string().front() == '$') out.push_back(ref_name(value.as_string()));
        return;
    }
    if (value.is_array() || value.is_object()) {
        for (const Json& item : value.items()) collect_refs(item, out);
    }
}

std::string message_of(const Json& error) {
    if (error["message"].is_string() && !error["message"].as_string().empty()) return error["message"].as_string();
    return error["code"].is_string() ? error["code"].as_string() : std::string("it was refused");
}

Status run_starter_ops(ui::EditorController& c, const ui::MapTemplate& t) {
    Status     out;
    const auto skip = [&](const std::string& say, const std::string& why) {
        ui::note_skipped_starter_step(c, say);
        out.add({Severity::Warning, "TEMPLATE.STARTER_STEP_SKIPPED", t.title + ": \"" + say + "\" was skipped: " + why, t.key, {}});
    };
    const std::filesystem::path file = t.folder / t.ops;
    std::ifstream               in(file, std::ios::binary);
    const std::string           text = in ? std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()) : std::string();
    const std::optional<Json>   parsed = text.empty() ? std::nullopt : Json::parse(text);
    if (!parsed || !(*parsed)["steps"].is_array()) {
        ui::note_skipped_starter_step(c, "all its extra steps");
        out.add({Severity::Warning, "TEMPLATE.STARTER_STEPS",
                 "The map was made from " + t.title + " without its extra steps: " + echo::path_utf8(file.filename()) + " could not be read.",
                 t.key, {}});
        return out;
    }

    // A step this build cannot run is dropped before the batch, with every later step that names what it made:
    // an unknown op or an unbound reference would otherwise refuse the whole batch.
    std::map<std::string, std::string, std::less<>> lost;   // `as` name -> the skipped step's words
    std::vector<std::string>                        sent;   // the words of each op in the batch, by index
    Json                                            ops = Json::array();
    for (const Json& entry : (*parsed)["steps"].items()) {
        const Json&       op = entry["op"];
        const std::string say = entry["say"].is_string() ? entry["say"].as_string() : op["op"].as_string();
        std::string       why;
        if (agent::find_op(op["op"].as_string()) == nullptr) {
            why = "this editor has no \"" + op["op"].as_string() + "\" step.";
        } else {
            std::vector<std::string> refs;
            collect_refs(op, refs);
            for (const std::string& r : refs) {
                if (const auto at = lost.find(r); at != lost.end()) {
                    why = "it needs \"" + at->second + "\", which was skipped.";
                    break;
                }
            }
        }
        if (!why.empty()) {
            skip(say, why);
            if (op["as"].is_string()) lost.emplace(ref_name(op["as"].as_string()), say);
            continue;
        }
        // Until the level it copies from is read, a step is refused as busy, and nobody is here to ask again.
        const auto wait_until = [](const auto& ready) { while (!ready()) std::this_thread::sleep_for(std::chrono::milliseconds(20)); };
        if (op["op"].as_string() == "screen.new") {
            namespace canvas = ui::inspect::canvas;
            canvas::set_canvas_store(canvas::stock_canvas_store(c.session().corpus()));   // else only the first drawn map sets it
            wait_until([&] { return ui::screen_edits::new_screen_ready(c, op["shape"].as_string()); });
        }
        if (const Json& kind = op["from"]["kind"]; kind.is_string() && agent::template_services().ready) {
            wait_until([&] { return agent::template_services().ready(kind.as_string()); });
        }
        ops.push(op);
        sent.push_back(say);
    }
    if (sent.empty()) return out;

    Json args = Json::object();
    args.set("label", (*parsed)["label"].is_string() ? (*parsed)["label"].as_string() : t.title);
    args.set("atomic", false);
    args.set("ops", std::move(ops));
    mcp::MainQueue        queue;
    agent::Bridge         bridge(c, queue);
    const mcp::ToolResult result = agent::run_edit(bridge, args.dump());
    const Json            reply = Json::parse(result.json).value_or(Json::object());
    if (result.is_error) {
        for (const std::string& say : sent) skip(say, message_of(reply));
        return out;
    }
    for (const Json& row : reply["ops"].items()) {
        if (row["ok"].as_bool(true)) continue;
        const std::size_t i = static_cast<std::size_t>(row["i"].as_number(-1));
        skip(i < sent.size() ? sent[i] : row["op"].as_string(), message_of(row["error"]));
    }
    return out;
}

const bool kRegistered = [] {
    ui::set_template_post_create(run_starter_ops);
    return true;
}();

}  // namespace
}  // namespace echo::shell
