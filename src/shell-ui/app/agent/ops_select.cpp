// Edit > Select for the assistant (W7-SELECT): select.inverse / select.children / select.parent, the same calls the
// menu makes (ui/view_hide.hpp), and the `selection` entity, whose `pivot` field is the gizmo's pivot mode.
#include <memory>
#include <string>
#include <string_view>

#include <ui/controller.hpp>
#include <ui/view_hide.hpp>

#include "agent/entity_registry.hpp"
#include "agent/json_util.hpp"
#include "agent/op_registry.hpp"

namespace echo::agent {
namespace {

Result<OpResult> select(OpContext& ctx, const ui::SelectOutcome& outcome) {
    if (!ctx.dry_run) {
        ctx.shell.select(outcome.ids, ui::SelectMode::Replace);
        ctx.scope.keep_selection();
    }
    Json value = Json::object();
    value.set("selected", Json(static_cast<u64>(outcome.ids.size())));
    value.set("left_out_hidden", Json(static_cast<u64>(outcome.hidden)));
    value.set("left_out_locked", Json(static_cast<u64>(outcome.locked)));
    OpResult result;
    result.value_json = value.dump();
    result.resolved = static_cast<u32>(outcome.ids.size());
    return result;
}

Result<OpResult> run_inverse(OpContext& ctx, const Json&) { return select(ctx, ui::inverse_selection(ctx.shell)); }

Result<OpResult> run_children(OpContext& ctx, const Json&) {
    if (ctx.shell.selection().empty()) return failed("E_ARGS", "select.children: nothing is selected; select the parents first (the select op)");
    const ui::SelectOutcome outcome = ui::children_of_selection(ctx.shell);
    if (outcome.ids.empty() && outcome.hidden + outcome.locked == 0) return failed("E_TARGET_UNKNOWN", "select.children: nothing is under the selected objects");
    return select(ctx, outcome);
}

Result<OpResult> run_parent(OpContext& ctx, const Json&) {
    if (ctx.shell.selection().empty()) return failed("E_ARGS", "select.parent: nothing is selected; select the children first (the select op)");
    const ui::SelectOutcome outcome = ui::parents_of_selection(ctx.shell);
    if (outcome.ids.empty() && outcome.hidden + outcome.locked == 0) return failed("E_TARGET_UNKNOWN", "select.parent: the selected objects are at the top of the level");
    return select(ctx, outcome);
}

class SelectionAdapter final : public EntityAdapter {
public:
    std::string_view kind() const override { return "selection"; }
    std::string_view summary() const override {
        return "The editor's selection (one entity, id selection). pivot is where the gizmo turns and scales it: last "
               "(the last selected object), centre (the middle of the selection), each (every object about its own "
               "origin) or bottom (the middle of the selection's underside); saved with the project's view state. "
               "count is how many objects are selected; change the selection with select, select.inverse, "
               "select.children and select.parent.";
    }
    std::vector<FieldDescriptor> kind_fields() const override {
        FieldDescriptor pivot;
        pivot.label = "pivot";
        pivot.type = FieldType::Enum;
        pivot.editable = true;
        for (const ui::PivotModeName& name : ui::kPivotModeNames) pivot.items.emplace_back(name.key);
        FieldDescriptor count;
        count.label = "count";
        count.type = FieldType::Number;
        count.why_readonly = "change the selection with the select ops";
        return {std::move(pivot), std::move(count)};
    }
    void enumerate(const EntityScope& scope, const std::function<bool(Entity&&)>& emit) const override {
        if (!scope.unscoped || scope.shell == nullptr) return;
        Entity e;
        e.id = "selection";
        emit(std::move(e));
    }
    FieldRead read(const EntityScope& scope, const Entity&, const FieldDescriptor& d) const override {
        FieldRead r;
        if (scope.shell == nullptr) return r;
        if (d.label == "pivot") r.value = Json(ui::kPivotModeNames[static_cast<std::size_t>(ui::pivot_mode(*scope.shell))].key);
        else if (d.label == "count") r.value = Json(static_cast<u64>(scope.shell->selection().size()));
        return r;
    }
    Status write(OpContext& ctx, const Entity&, const Json& fields) const override {
        const Json* const pivot = fields.find("pivot");
        if (pivot == nullptr) return {};
        const std::optional<ui::PivotMode> mode = ui::pivot_mode_of(pivot->as_string());
        if (!mode) return Status(std::vector<Diagnostic>{agent_error("E_FIELD_ENUM", "selection: pivot is one of last, centre, each, bottom", {})});
        if (!ctx.dry_run) ui::set_pivot_mode(ctx.shell, *mode);   // view state: no undo step
        return {};
    }
    std::vector<std::string_view> written_labels() const override { return {"pivot"}; }
};

void add_op(std::string name, std::string summary, Result<OpResult> (*run)(OpContext&, const Json&)) {
    OpDef op;
    op.signature = name + " {}";
    op.examples  = {R"({"op":")" + name + R"("})"};
    op.name      = std::move(name);
    op.summary   = std::move(summary);
    op.undoable  = false;
    op.run       = run;
    register_op(std::move(op));
}

const bool registered = [] {
    add_op("select.inverse",
           "More > Select the opposite: selects every object that is not selected now. Hidden and locked objects "
           "are left out, as a click would leave them. Returns {selected, left_out_hidden, left_out_locked}.",
           run_inverse);
    add_op("select.children",
           "Edit > Select > Select children: replaces the selection with what is directly under each selected object "
           "(run it again to go one level further down). Hidden and locked objects are left out.",
           run_children);
    add_op("select.parent",
           "Edit > Select > Select parent: replaces the selection with the object each selected object is under. "
           "Hidden and locked parents are left out.",
           run_parent);
    register_entity_adapter(std::make_unique<SelectionAdapter>());
    return true;
}();

}  // namespace
}  // namespace echo::agent
