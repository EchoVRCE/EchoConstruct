// The `set` entity (W7-SELECT): the Sets strip's rows. A set is editor-side (ui/scene_groups.hpp): kept beside the
// project, never in the level or the export. Making, naming, filling and removing one are undo steps.
#include <memory>
#include <string>
#include <string_view>

#include <ui/controller.hpp>
#include <ui/scene_groups.hpp>

#include "agent/entity_registry.hpp"
#include "agent/json_util.hpp"
#include "agent/op_registry.hpp"

namespace echo::agent {
namespace {

constexpr std::string_view kPrefix = "set:";

// scene_sets follows the controller (a replaced document, a first save), so it takes it non-const; reads here change
// nothing the caller can see.
std::span<const ui::SetView> sets_of(const EntityScope& scope) {
    if (scope.shell == nullptr || !scope.shell->session().is_open()) return {};
    return ui::scene_sets(const_cast<ui::EditorController&>(*scope.shell));
}

Status refused(std::string code, std::string message) { return Status(std::vector<Diagnostic>{agent_error(std::move(code), std::move(message), {})}); }

// "a:12, a:14": each part is an id as any op takes it.
Result<std::vector<ActorId>> members_arg(OpContext& ctx, std::string_view list) {
    Json ids = Json::array();
    while (!list.empty()) {
        const std::size_t comma = std::min(list.find(','), list.size());
        std::string_view  part = list.substr(0, comma);
        list.remove_prefix(std::min(comma + 1, list.size()));
        while (!part.empty() && part.front() == ' ') part.remove_prefix(1);
        while (!part.empty() && part.back() == ' ') part.remove_suffix(1);
        if (!part.empty()) ids.push(Json(part));
    }
    Result<std::vector<std::string>> handles = resolve_targets(ctx, ids);
    if (!handles.has_value()) return Result<std::vector<ActorId>>(std::vector<Diagnostic>(handles.diagnostics().begin(), handles.diagnostics().end()));
    return live_actors(ctx, handles.value());
}

class SetAdapter final : public EntityAdapter {
public:
    std::string_view kind() const override { return "set"; }
    std::string_view summary() const override {
        return "The map's folders (the Scene list): named lists of objects to select, show and lock together; an "
               "object can be in several; add keeps it in the others. id is set:<name>. Fields: name, colour, shown (false hides the members), locked, "
               "members (how many are in the level), add and remove (object ids to put in or take out, separated by "
               "commas). set_fields with kind \"set\" on a name no set has makes that set; name null removes the set "
               "(its objects stay). find {where:{in_set:\"<name>\"}} lists the members. Editor-side: never "
               "exported.";
    }
    std::vector<FieldDescriptor> kind_fields() const override {
        const auto field = [](std::string label, FieldType type, bool editable) {
            FieldDescriptor d;
            d.label = std::move(label);
            d.type = type;
            d.editable = editable;
            return d;
        };
        std::vector<FieldDescriptor> out{field("name", FieldType::Text, true), field("colour", FieldType::Enum, true),
                                         field("shown", FieldType::Bool, true), field("locked", FieldType::Bool, true),
                                         field("members", FieldType::Number, false), field("add", FieldType::Text, true),
                                         field("remove", FieldType::Text, true)};
        out[0].nullable = true;
        for (std::string_view colour : ui::kSetColours) out[1].items.emplace_back(colour);
        out[4].why_readonly = "put objects in and take them out with the add and remove fields";
        return out;
    }
    void enumerate(const EntityScope& scope, const std::function<bool(Entity&&)>& emit) const override {
        if (!scope.unscoped) return;
        const std::span<const ui::SetView> sets = sets_of(scope);
        for (std::size_t i = 0; i < sets.size(); ++i) {
            if (!emit(entity(sets[i].name, i + 1))) return;
        }
    }
    std::optional<Entity> resolve(const EntityScope& scope, std::string_view id, std::string_view sub) const override {
        if (!id.starts_with(kPrefix) || id.size() == kPrefix.size() || !sub.empty() || scope.shell == nullptr) return std::nullopt;
        const std::string_view             name = id.substr(kPrefix.size());
        const std::span<const ui::SetView> sets = sets_of(scope);
        for (std::size_t i = 0; i < sets.size(); ++i) {
            if (sets[i].name == name) return entity(name, i + 1);
        }
        return entity(name, 0);   // not made yet: a write makes it, reads have no values
    }
    FieldRead read(const EntityScope& scope, const Entity& e, const FieldDescriptor& d) const override {
        FieldRead                          r;
        const std::span<const ui::SetView> sets = sets_of(scope);
        if (e.key[0] == 0 || e.key[0] > sets.size()) return r;
        const ui::SetView& set = sets[e.key[0] - 1];
        if (d.label == "name") r.value = Json(set.name);
        else if (d.label == "colour") r.value = Json(ui::kSetColours[set.colour]);
        else if (d.label == "shown") r.value = Json(set.shown);
        else if (d.label == "locked") r.value = Json(set.locked);
        else if (d.label == "members") r.value = Json(static_cast<u64>(set.members));
        return r;
    }
    Status write(OpContext& ctx, const Entity& e, const Json& fields) const override {
        std::string_view id;   // "<prefix><set name>"; a keyed id stays empty and names no set
        if (const auto id_text = e.id.text_form()) id = *id_text;
        if (!id.starts_with(kPrefix)) {
            Status unknown;
            unknown.add(agent_error("E_TARGET_UNKNOWN", "set: the id names no set", {}));
            return unknown;
        }
        std::string       name(id.substr(kPrefix.size()));
        const bool        exists = e.key[0] != 0;
        const Json* const colour = fields.find("colour");
        const Json* const renamed = fields.find("name");
        const bool        remove = renamed != nullptr && renamed->is_null();
        std::optional<u8> colour_index;
        if (colour != nullptr) {
            const auto found = std::ranges::find(ui::kSetColours, std::string_view(colour->as_string()));
            if (found == ui::kSetColours.end()) return refused("E_FIELD_ENUM", "set: colour is one of red, orange, yellow, green, teal, blue, purple, grey");
            colour_index = static_cast<u8>(found - ui::kSetColours.begin());
        }
        if (renamed != nullptr && !remove && renamed->as_string().empty()) return refused("E_FIELD_RANGE", "set: name takes the set's new name");
        if (remove && !exists) return refused("E_TARGET_UNKNOWN", "set: there is no set named " + name + " to remove");
        std::vector<ActorId> adding, removing;
        for (const auto& [label, into] : {std::pair{"add", &adding}, std::pair{"remove", &removing}}) {
            const Json* const ids = fields.find(label);
            if (ids == nullptr) continue;
            Result<std::vector<ActorId>> actors = members_arg(ctx, ids->as_string());
            if (!actors.has_value()) return Status(std::vector<Diagnostic>(actors.diagnostics().begin(), actors.diagnostics().end()));
            *into = std::move(actors.value());
        }
        if (ctx.dry_run) return {};   // not a document edit: the batch's rollback cannot revert it

        ui::EditorController& c = ctx.shell;
        if (remove) return ui::remove_set(c, name);
        Status status;
        const auto run = [&status](const Status& step) {
            for (const Diagnostic& d : step.diagnostics()) status.add(d);
            return step.ok();
        };
        if (!exists) {
            const Result<std::string> made = ui::make_set(c, {}, name);
            if (!made.has_value()) return Status(std::vector<Diagnostic>(made.diagnostics().begin(), made.diagnostics().end()));
            name = made.value();
        }
        if (!adding.empty() && !run(ui::add_to_set(c, name, adding))) return status;
        if (!removing.empty() && !run(ui::remove_from_set(c, name, removing))) return status;
        if (colour_index && !run(ui::set_set_colour(c, name, *colour_index))) return status;
        if (const Json* shown = fields.find("shown"); shown != nullptr && !run(ui::show_set(c, name, shown->as_bool()))) return status;
        if (const Json* locked = fields.find("locked"); locked != nullptr && !run(ui::lock_set(c, name, locked->as_bool()))) return status;
        if (renamed != nullptr) run(ui::rename_set(c, name, renamed->as_string()));
        return status;
    }
    std::vector<std::string_view> written_labels() const override { return {"name", "colour", "shown", "locked", "add", "remove"}; }

private:
    static Entity entity(std::string_view name, std::size_t index_plus_one) {
        Entity e;
        e.id = std::string(kPrefix) + std::string(name);
        e.key[0] = index_plus_one;
        return e;
    }
};

const bool registered = [] {
    register_entity_adapter(std::make_unique<SetAdapter>());
    return true;
}();

}  // namespace
}  // namespace echo::agent
