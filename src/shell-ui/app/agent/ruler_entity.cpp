// The `ruler` entity: the rulers Measure keeps (ui/rulers.hpp). find, describe and set_fields reach them as any
// other kind; create's `ruler` source keeps a new one; setting `kept` false removes one. Editor view only: no undo
// step, nothing in the level or its export.
#include <algorithm>
#include <charconv>
#include <cmath>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <ui/rulers.hpp>

#include "agent/entity_registry.hpp"
#include "agent/json_util.hpp"
#include "agent/op_registry.hpp"

namespace echo::agent {
namespace {

constexpr std::string_view kPrefix = "ruler:";

std::string handle(u32 id) { return std::string(kPrefix) + std::to_string(id); }

std::optional<u32> id_of(std::string_view handle) {
    if (!handle.starts_with(kPrefix)) return std::nullopt;
    handle.remove_prefix(kPrefix.size());
    u32 id = 0;
    const auto [end, ec] = std::from_chars(handle.data(), handle.data() + handle.size(), id);
    if (ec != std::errc() || end != handle.data() + handle.size() || id == 0) return std::nullopt;
    return id;
}

Entity entity_of(const ui::Ruler& r) {
    Entity e;
    e.id = handle(r.id);
    e.pos = Vec3{(r.from.x + r.to.x) * 0.5f, (r.from.y + r.to.y) * 0.5f, (r.from.z + r.to.z) * 0.5f};
    e.key[0] = r.id;
    return e;
}

FieldDescriptor field(std::string label, FieldType type, bool editable, std::string units = {}, std::string why_readonly = {}) {
    FieldDescriptor d;
    d.label = std::move(label);
    d.type = type;
    d.units = std::move(units);
    d.editable = editable;
    d.why_readonly = std::move(why_readonly);
    return d;
}

class RulerAdapter final : public EntityAdapter {
public:
    std::string_view kind() const override { return "ruler"; }
    std::string_view summary() const override {
        return "The rulers kept from Measure (ids ruler:<n>): a named line between two points that stays in the viewport "
               "with its length. Editor view only: not part of the level or its export, no undo step, saved beside the "
               "project. Keep one with create {from:{ruler:{to:[x,y,z], name?}}, at:[x,y,z]}; change it with set_fields "
               "{id:\"ruler:<n>\", kind:\"ruler\", fields:{name, from, to}}; remove it with fields:{kept:false}.";
    }
    std::vector<FieldDescriptor> kind_fields() const override {
        return {field("name", FieldType::Text, true), field("from", FieldType::Vec3, true, "m"), field("to", FieldType::Vec3, true, "m"),
                field("length", FieldType::Number, false, "m", "E_FIELD_READONLY: the length follows from and to"),
                field("across", FieldType::Number, false, "m", "E_FIELD_READONLY: the level distance follows from and to"),
                field("height", FieldType::Number, false, "m", "E_FIELD_READONLY: the height difference follows from and to"),
                field("kept", FieldType::Bool, true)};
    }
    void enumerate(const EntityScope& scope, const std::function<bool(Entity&&)>& emit) const override {
        if (scope.shell == nullptr) return;
        for (const ui::Ruler& r : ui::rulers(*scope.shell).rulers) {
            Entity e = entity_of(r);
            if (!scope.unscoped && !scope.has_point(*e.pos)) continue;
            if (!emit(std::move(e))) return;
        }
    }
    std::optional<Entity> resolve(const EntityScope& scope, std::string_view id, std::string_view sub) const override {
        const std::optional<u32> ruler_id = id_of(id);
        if (scope.shell == nullptr || !ruler_id || !sub.empty()) return std::nullopt;
        const ui::Ruler* r = ui::find_ruler(*scope.shell, *ruler_id);
        return r == nullptr ? std::nullopt : std::optional<Entity>(entity_of(*r));
    }
    FieldRead read(const EntityScope& scope, const Entity& e, const FieldDescriptor& d) const override {
        FieldRead        out;
        const ui::Ruler* r = scope.shell == nullptr ? nullptr : ui::find_ruler(*scope.shell, static_cast<u32>(e.key[0]));
        if (r == nullptr) return out;
        const f32 dx = r->to.x - r->from.x, dz = r->to.z - r->from.z;
        if (d.label == "name") out.value = Json(r->name);
        else if (d.label == "from") out.value = vec_json(r->from, 3);
        else if (d.label == "to") out.value = vec_json(r->to, 3);
        else if (d.label == "length") out.value = num(ui::ruler_length(*r), 3);
        else if (d.label == "across") out.value = num(std::sqrt(dx * dx + dz * dz), 3);
        else if (d.label == "height") out.value = num(r->to.y - r->from.y, 3);
        else if (d.label == "kept") out.value = Json(true);
        return out;
    }
    Status write(OpContext& ctx, const Entity& e, const Json& fields) const override {
        Status        status;
        const u32     id = static_cast<u32>(e.key[0]);
        ui::RulerEdit edit;
        bool          remove = false;
        const auto bad = [&](std::string code, std::string message) { status.add(agent_error(std::move(code), std::move(message), {})); };
        for (std::size_t i = 0; fields.is_object() && i < fields.keys().size(); ++i) {
            const std::string& label = fields.keys()[i];
            const Json&        value = fields.items()[i];
            Vec3               point{};
            if (label == "name") {
                if (value.is_string()) edit.name = value.as_string();
                else bad("E_FIELD_TYPE", "ruler: name is text");
            } else if (label == "from" || label == "to") {
                if (read_vec3(value, point)) (label == "from" ? edit.from : edit.to) = point;
                else bad("E_FIELD_TYPE", "ruler: " + label + " is a position [x,y,z] in metres");
            } else if (label == "kept") {
                if (value.is_bool()) remove = !value.as_bool();
                else bad("E_FIELD_TYPE", "ruler: kept is true or false; false removes the ruler");
            } else {
                bad("E_FIELD_UNKNOWN", "ruler: no field " + label + "; the fields you can set are name, from, to and kept");
            }
        }
        const ui::Ruler* now = ui::find_ruler(ctx.shell, id);
        if (now == nullptr) bad("E_TARGET_GONE", "ruler: " + ui::shown_key_text(e.id, ctx.shell.session().names(), &ctx.shell.document()) + " is no longer kept; find {kinds:[\"ruler\"]} lists the ones that are");
        if (!status.ok() || ctx.dry_run) return status;   // view state: the batch's rollback cannot revert it
        if (remove) {
            ui::remove_ruler(ctx.shell, id);
            return status;
        }
        if (const ui::RulerChange change = ui::edit_ruler(ctx.shell, id, edit); !change.refusal.empty()) bad("E_FIELD_RANGE", "ruler: " + change.refusal);
        return status;
    }
    std::vector<std::string_view> written_labels() const override { return {"name", "from", "to", "kept"}; }
};

Status check_ruler_source(const OpContext& ctx, const Json& from) {
    Status status;
    Vec3   to{};
    if (!from.is_object() || !read_vec3(from["to"], to)) {
        status.add(agent_error("E_ARGS", R"(create: a ruler is {"ruler":{"to":[x,y,z],"name":"..."}} with `at` as its other end)", {}));
    } else if (from.find("name") && !from["name"].is_string()) {
        status.add(agent_error("E_ARGS", "create: a ruler's name is text", {}));
    } else if (ui::rulers(ctx.shell).rulers.size() >= ui::kMaxRulers) {
        status.add(agent_error("E_LIMIT", "create: this level already keeps " + std::to_string(ui::kMaxRulers) + " rulers; remove one with set_fields {kept:false}", {}));
    }
    return status;
}

Result<OpResult> run_ruler_source(OpContext& ctx, const Json& from, const Trs& at) {
    if (const Status checked = check_ruler_source(ctx, from); !checked.ok()) {
        return Result<OpResult>(std::vector<Diagnostic>(checked.diagnostics().begin(), checked.diagnostics().end()));
    }
    Vec3 to{};
    read_vec3(from["to"], to);
    if (ctx.dry_run) return OpResult{};
    const ui::RulerChange kept = ui::keep_ruler(ctx.shell, at.pos, to, from["name"].is_string() ? from["name"].as_string() : std::string());
    if (!kept.refusal.empty()) return failed("E_ARGS", "create: " + kept.refusal);
    OpResult result;
    result.added = {handle(kept.id)};
    if (const std::string_view unsaved = ui::rulers_unsaved_reason(ctx.shell); !unsaved.empty()) result.warnings.emplace_back(unsaved);
    return result;
}

const bool registered = [] {
    register_entity_adapter(std::make_unique<RulerAdapter>());
    CreateSource ruler;
    ruler.key       = "ruler";
    ruler.signature = R"(create {from:{ruler:{to:[x,y,z], name?}}, at:[x,y,z]})";
    ruler.summary   = "Keeps a ruler from `at` to `to`, as Measure's Keep does: a named line with its length that stays in the "
                      "viewport. Editor view only: not in the level, its export or undo. Returns its id (ruler:<n>).";
    ruler.examples  = {R"({"op":"create","from":{"ruler":{"to":[4,1,2],"name":"Doorway"}},"at":[0,1,2]})"};
    ruler.check     = check_ruler_source;
    ruler.run       = run_ruler_source;
    register_create_source(std::move(ruler));
    return true;
}();

}  // namespace

std::optional<Result<OpResult>> delete_rulers(OpContext& ctx, const Json& ids) {
    std::vector<std::string> handles;
    if (ids.is_string()) handles.push_back(ids.as_string());
    else if (ids.is_array()) {
        for (const Json& id : ids.items()) handles.push_back(id.is_string() ? id.as_string() : std::string());
    }
    const auto is_ruler = [](const std::string& h) { return h.starts_with(kPrefix); };
    if (handles.empty() || std::ranges::none_of(handles, is_ruler)) return std::nullopt;
    if (!std::ranges::all_of(handles, is_ruler)) return failed("E_ARGS", "delete: delete rulers and objects in separate ops");
    std::vector<u32> removing;
    for (const std::string& h : handles) {
        const std::optional<u32> id = id_of(h);
        if (!id) return failed("E_TARGET_UNKNOWN", "delete: \"" + h + "\" is not a ruler id (ruler:<n>)");
        if (ui::find_ruler(ctx.shell, *id) == nullptr) return failed("E_TARGET_GONE", "delete: " + h + " is no longer kept; find {kinds:[\"ruler\"]} lists the ones that are");
        if (std::ranges::find(removing, *id) == removing.end()) removing.push_back(*id);
    }
    OpResult result;
    for (const u32 id : removing) {
        if (!ctx.dry_run) ui::remove_ruler(ctx.shell, id);   // view state: no undo step, as with set_fields kept:false
        result.removed.push_back(handle(id));
    }
    return result;
}

}  // namespace echo::agent
