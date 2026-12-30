// FW-VOLUMES (FEATURES_MASTER_DESIGN 2.2): the agent's `create {volume}` source and the `volume_kinds` read, the
// same table and the same place_volume_kind the Add > Gameplay > Volume... rows use.
#include <string>
#include <vector>

#include <ui/controller.hpp>
#include <ui/session.hpp>
#include <ui/volume_kinds.hpp>

#include "../add_catalog.hpp"
#include "row_source.hpp"
#include "json_util.hpp"
#include "op_registry.hpp"

namespace echo::shell {
namespace {
VolumeAgentHooks g_volume_agent_hooks;
}  // namespace

void set_volume_agent_hooks(const VolumeAgentHooks& hooks) noexcept { g_volume_agent_hooks = hooks; }
}  // namespace echo::shell

namespace echo::agent {
namespace {

namespace vk = ui::volumes;

constexpr std::string_view kUsage =
    R"(create: {"volume":{"kind":"<key>","params"?:[{"name":"x","literal":"12.5"}],"half_size"?:[x,y,z],"points"?:[[x,y,z],...]}}; ec_read volume_kinds lists the keys)";

const char* base_name(vk::Base b) {
    switch (b) {
        case vk::Base::Component: return "component";
        case vk::Base::Scripted: return "scripted";
        case vk::Base::Route: return "route";
        case vk::Base::Path: return "path";
    }
    return "component";
}
const char* evidence_name(ui::evidence::Evidence e) {
    switch (e) {
        case ui::evidence::Evidence::Verified: return "V";
        case ui::evidence::Evidence::Read: return "R";
        case ui::evidence::Evidence::Assumed: return "A";
    }
    return "A";
}

struct VolumeFrom {
    std::string                         kind;
    std::vector<model::mode::PartArg>   params;
    std::vector<Vec3>                   points;
    std::optional<Vec3>                 half_size;
};

Result<VolumeFrom> read_from(const Json& from) {
    const auto bad = [] { return Result<VolumeFrom>(std::vector<Diagnostic>{agent_error("E_ARGS", std::string(kUsage))}); };
    if (!from.is_object() || !from["kind"].is_string()) return bad();
    VolumeFrom out;
    out.kind = from["kind"].as_string();
    for (const std::string& key : from.keys())
        if (key != "kind" && key != "half_size" && key != "params" && key != "points") return bad();
    if (const Json* params = from.find("params")) {
        if (!params->is_array()) return bad();
        for (const Json& p : params->items()) {
            if (!p["name"].is_string() || !(p["literal"].is_string() || p["literal"].is_number())) return bad();
            out.params.push_back({p["name"].as_string(), p["literal"].is_string() ? p["literal"].as_string() : num(p["literal"].as_number(), 6).dump()});
        }
    }
    if (const Json* half = from.find("half_size")) {
        Vec3 v{};
        if (!read_vec3(*half, v)) return bad();
        out.half_size = v;
    }
    if (const Json* points = from.find("points")) {
        if (!points->is_array()) return bad();
        for (const Json& p : points->items()) {
            Vec3 v{};
            if (!read_vec3(p, v)) return bad();
            out.points.push_back(v);
        }
    }
    return out;
}

Status check_volume(const OpContext&, const Json& from) {
    Result<VolumeFrom> parsed = read_from(from);
    if (!parsed.has_value()) return Status(std::vector<Diagnostic>(parsed.diagnostics().begin(), parsed.diagnostics().end()));
    const vk::VolumeKind* kind = vk::volume_kind(parsed.value().kind);
    if (kind == nullptr) return Status(std::vector<Diagnostic>{agent_error("VOLKIND.UNKNOWN", "create: \"" + parsed.value().kind + "\" is no volume kind; ec_read volume_kinds lists them")});
    if (!kind->offered()) return Status(std::vector<Diagnostic>{agent_error("VOLKIND.NOT_OFFERED", "create: " + kind->label + ": " + vk::not_offered_why(*kind))});
    return {};
}

Result<OpResult> run_volume(OpContext& ctx, const Json& from, const Trs& at) {
    Result<VolumeFrom> parsed = read_from(from);
    if (!parsed.has_value()) return failed_from(parsed);
    const shell::VolumeAgentHooks& hooks = shell::g_volume_agent_hooks;
    if (hooks.shell_for == nullptr || hooks.place == nullptr)
        return failed("E_UNAVAILABLE", "create volume: volumes are placed by the editor, and this host has none");
    shell::Shell* s = hooks.shell_for(ctx.shell);
    if (s == nullptr) return failed("E_UNAVAILABLE", "create volume: the editor window has not drawn yet; try again after its first frame");
    shell::AddPlace place;
    place.at = at.pos;
    const Status placed = hooks.place(*s, parsed.value().kind, place, parsed.value().params, parsed.value().points, parsed.value().half_size);
    if (!placed.ok()) return settle(placed, {});
    OpResult result;
    for (const ActorId id : ctx.shell.selection().actors())
        if (std::optional<std::string> handle = agent::handle_of_id(ctx.shell.document(), id)) result.added.push_back(std::move(*handle));
    if (result.added.empty()) return failed("E_NOTHING_CREATED", "create volume: the placement selected no object");
    return settle(placed, std::move(result));
}

Result<std::string> read_volume_kinds(const ReadContext&, const Json&) {
    Json rows = Json::array();
    for (const vk::VolumeKind& k : vk::volume_kinds()) {
        Json row = Json::object();
        row.set("key", k.key);
        row.set("label", k.label);
        row.set("base", base_name(k.base));
        row.set("offered", k.offered());
        row.set("why", k.offered() ? k.description : vk::not_offered_why(k));
        row.set("evidence", evidence_name(k.evidence));
        row.set("ingame", k.ingame);
        rows.push(std::move(row));
    }
    Json out = Json::object();
    out.set("kinds", std::move(rows));
    return out.dump();
}

const bool registered = [] {
    CreateSource volume;
    volume.key       = "volume";
    volume.signature = R"(create {from:{volume:{kind, half_size?, params?, points?}}, at})";
    volume.summary   = "One of the zones of Library > Gameplay, placed as its tile places it: kind is a volume_kinds key; "
                       "params are the starter's {name, literal} (the return zone's x, y, z; an object as \"actor:<nodeid>\"); "
                       "points (world, 2 to 64) lay a push path; half_size (metres) sizes a Scripted, Path or from-scratch "
                       "kind as it is placed. Returns the new objects.";
    volume.schema_json = R"({"type":"object","required":["kind"],"properties":{"kind":{"type":"string"},)"
                         R"("half_size":{"type":"array","minItems":3,"maxItems":3,"items":{"type":"number"}},)"
                         R"("params":{"type":"array","items":{"type":"object","required":["name","literal"]}},)"
                         R"("points":{"type":"array","maxItems":64,"items":{"type":"array","minItems":3,"maxItems":3}}}})";
    volume.examples = {R"({"op":"create","from":{"volume":{"kind":"kill"}},"at":[0,0,0]})",
                       R"({"op":"create","from":{"volume":{"kind":"out_of_bounds_return","params":[{"name":"x","literal":"0"},{"name":"y","literal":"2"},{"name":"z","literal":"0"}]}},"at":[0,-20,0]})",
                       R"({"op":"create","from":{"volume":{"kind":"push_path","points":[[0,1,0],[10,1,0],[10,6,8]]}},"at":[0,1,0]})"};
    volume.check = check_volume;
    volume.run   = run_volume;
    register_create_source(std::move(volume));

    ReadKindDef kinds;
    kinds.kind      = "volume_kinds";
    kinds.signature = "volume_kinds {}";
    kinds.summary   = "Every row of the Volume... menu: key, label, base, offered, why (a greyed row's reason, else what it does), "
                      "evidence (V, R or A) and ingame (the in-game check that confirms it).";
    kinds.examples  = {R"({"kind":"volume_kinds"})"};
    kinds.run       = read_volume_kinds;
    register_read_kind(std::move(kinds));
    return true;
}();

}  // namespace
}  // namespace echo::agent
