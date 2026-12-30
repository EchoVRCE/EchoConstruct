// ec_read material.params (GOALFLASH-R GF-2): each material an object draws, with its colour and real shader parameters by
// name, the authored value, and whether data/materials/emissive_params.tsv calls it emissive; or, with scan "emissive",
// the level's objects whose materials have an emissive tint (what the Goal flash starter's object list offers), each with
// glows_now (one of those materials emits now: the starter ticks it by default).
#include <ui/controller.hpp>
#include <ui/object_glow.hpp>
#include <ui/session.hpp>
#include "op_registry.hpp"
#include "row_source.hpp"

namespace echo::agent {
namespace {

Result<std::string> refused(std::string code, std::string message) {
    return Result<std::string>(std::vector<Diagnostic>{agent_error(std::move(code), std::move(message))});
}

Json param_json(const codecs::ShaderParam& p) {
    Json value = Json::array();
    for (u8 i = 0; i < p.count; ++i) value.push(static_cast<double>(p.value[i]));
    Json row = Json::object();
    row.set("name", p.name);
    row.set("kind", std::string(p.count == 1 ? "real" : "colour"));
    row.set("value", std::move(value));
    row.set("emissive", p.emissive);
    return row;
}

Result<std::string> read_material_params(const ReadContext& rc, const Json& args) {
    if (rc.shell == nullptr) return refused("E_INTERNAL", "material.params runs on the main thread");
    const model::Document& doc = rc.shell->document();
    Json out = Json::object();
    if (const Json* scan = args.find("scan")) {
        if (!scan->is_string() || scan->as_string() != "emissive") return refused("E_ARGS", "material.params: scan takes \"emissive\"");
        std::vector<ActorId> candidates;
        for (const model::Actor& a : doc.actors) candidates.push_back(a.id);
        Json objects = Json::array();
        for (const ui::GlowingObject& g : ui::glowing_objects(*rc.shell, candidates)) {
            const model::Actor* a = model::find_actor(doc, g.actor);
            if (a == nullptr) continue;
            Json tints = Json::array();
            for (const std::string& t : g.tints) tints.push(t);
            Json row = Json::object();
            row.set("object", handle_of(*a));
            row.set("tints", std::move(tints));
            row.set("glows_now", g.lit);
            objects.push(std::move(row));
        }
        out.set("objects", std::move(objects));
        return out.dump();
    }
    const Json* object = args.find("object");
    if (object == nullptr || !object->is_string()) return refused("E_ARGS", "material.params takes object (a handle) or scan \"emissive\"");
    const std::optional<ActorId> actor = actor_of_handle(doc, object->as_string());
    if (!actor) return refused("E_TARGET_UNKNOWN", "material.params: " + object->dump() + " names no object in the open level");
    const bool emissive_only = args.find("emissive_only") != nullptr && args.find("emissive_only")->as_bool();
    Json materials = Json::array();
    for (const ui::ObjectMaterialParams& m : ui::object_shader_params(*rc.shell, *actor)) {
        Json params = Json::array();
        for (const codecs::ShaderParam& p : m.params) {
            if (!emissive_only || p.emissive) params.push(param_json(p));
        }
        Json row = Json::object();
        row.set("material", m.material_name);
        row.set("params", std::move(params));
        materials.push(std::move(row));
    }
    out.set("materials", std::move(materials));
    return out.dump();
}

const bool registered = [] {
    ReadKindDef d;
    d.kind = "material.params";
    d.signature = "material.params {object | scan:\"emissive\", emissive_only?}";
    d.summary = "Each material an object draws, with its colour and real shader parameters by name (never a hex id): kind, the "
                "authored value (linear), and emissive (the name matches data/materials/emissive_params.tsv). A parameter with no "
                "known name is left out. scan \"emissive\" lists the level's objects whose materials have an emissive tint, with "
                "those tint names and glows_now (a material of it emits now, not just could): the objects the Goal flash "
                "starter can blink. Pass the glows_now ones as its objects unless the author asks for dark ones too.";
    d.schema_json = R"({"type":"object","properties":{"object":{"type":"string"},"scan":{"enum":["emissive"]},"emissive_only":{"type":"boolean"}}})";
    d.examples = {R"({"k":"material.params","object":"a:12"})", R"({"k":"material.params","scan":"emissive"})"};
    d.main_thread = true;
    d.cost_ms = 5.0;
    d.run = read_material_params;
    register_read_kind(std::move(d));
    return true;
}();

}  // namespace
}  // namespace echo::agent
