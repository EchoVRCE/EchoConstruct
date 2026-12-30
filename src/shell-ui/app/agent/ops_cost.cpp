// W2-COST: the map_cost read, the agent's view of the status chip and the Map cost window.
#include <string>
#include <ui/controller.hpp>
#include <ui/map_cost.hpp>
#include <ui/session.hpp>
#include "json_util.hpp"
#include "op_registry.hpp"

namespace echo::agent {
namespace {

Json column_json(const ui::CostColumn& c) {
    Json j = Json::object();
    j.set("measured", c.measured);
    j.set("missing", c.missing);
    j.set("percent", c.percent());
    j.set("triangles", c.triangles);
    j.set("texture_bytes", c.texture_bytes);
    j.set("ref_triangles", c.ref_triangles);
    j.set("ref_texture_bytes", c.ref_texture_bytes);
    j.set("memory_bytes", c.memory_bytes);
    j.set("ref_memory_bytes", c.ref_memory_bytes);
    j.set("ref_triangle_level", c.ref_triangle_level);
    j.set("ref_texture_level", c.ref_texture_level);
    return j;
}

Result<std::string> read_map_cost(const ReadContext& ctx, const Json& args) {
    ui::MapCostMeter& meter = ui::map_cost_meter();
    const bool        refresh = args["refresh"].as_bool();
    if (refresh) meter.refresh();
    const std::shared_ptr<const ui::MapCost> cost = meter.snapshot();
    Json out = Json::object();
    out.set("open", ctx.shell != nullptr && ctx.shell->session().is_open());
    out.set("measuring", meter.busy() || refresh);
    if (cost == nullptr) {
        out.set("cost", Json());
        return out.dump();
    }
    Json c = Json::object();
    c.set("basis", ui::cost_basis_text(*cost));
    c.set("revision", cost->revision);
    c.set("objects", cost->objects);
    c.set("draw_calls", cost->draw_calls);
    const ui::EditorSession* session = ctx.shell != nullptr && ctx.shell->session().is_open() ? &ctx.shell->session() : nullptr;
    const u32 helpers = session == nullptr ? 0 : std::min(ui::BakeHelpers(session->derived_light_tags()).count(session->document()), cost->lights);
    c.set("lights", cost->lights - helpers);
    if (helpers != 0) c.set("bake_lights", helpers);
    c.set("runtime_lights", cost->runtime_lights);
    c.set("scripts", cost->scripts);
    c.set("undecoded", cost->undecoded);
    c.set("pc", column_json(cost->pc));
    Json               quest = column_json(cost->quest);
    const ui::QuestFit fit = ui::quest_fit_now();
    if (fit.verdict != ui::QuestFit::Verdict::Measuring) {
        quest.set("percent", fit.percent);
        quest.set("fit", fit.text);
        quest.set("busiest_spot_triangles", *ui::busiest_quest_spot());
    }
    c.set("quest", std::move(quest));
    Json top = Json::array();
    for (const ui::CostContributor& contributor : cost->top) {
        Json row = Json::object();
        row.set("nodeid", id_json(HexKey(contributor.nodeid, foundation::k0xHex16)));
        row.set("name", contributor.name);
        row.set("triangles", contributor.triangles);
        row.set("draws", contributor.draws);
        top.push(std::move(row));
    }
    c.set("top", std::move(top));
    out.set("cost", std::move(c));
    return out.dump();
}

const bool registered = [] {
    ReadKindDef cost;
    cost.kind = "map_cost";
    cost.signature = "map_cost {refresh?}";
    cost.summary = "The Map cost window's numbers: triangles and texture memory for PC and for Quest, each against the heaviest stock "
                   "level of that platform (percent, ref_* and the level), objects, draw calls, lights, scripts, the top objects by "
                   "triangles, and `basis` (when and from what it was measured; it never goes without one). A column with measured "
                   "false says why in `missing`. refresh:true measures again now; `measuring` is true until the new numbers land.";
    cost.schema_json = R"({"type":"object","properties":{"refresh":{"type":"boolean"}}})";
    cost.examples = {R"({"kind":"map_cost"})", R"({"kind":"map_cost","refresh":true})"};
    cost.main_thread = true;
    cost.run = read_map_cost;
    register_read_kind(std::move(cost));
    return true;
}();

}  // namespace
}  // namespace echo::agent
