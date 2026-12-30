// The `script_placed_button` kind: the buttons a script on an ancestor shows and places when its menu opens
// (render::script_placed_buttons). The viewport draws them where the file leaves them; `shown` is the user's Hide.
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include <echo/renderer/scene.hpp>
#include <ui/controller.hpp>
#include <ui/object_ref.hpp>
#include <ui/stock_scripts.hpp>
#include <ui/view_hide.hpp>

#include "agent/entity_registry.hpp"
#include "agent/json_util.hpp"
#include "agent/op_registry.hpp"
#include "agent/scene_index.hpp"

namespace echo::agent {

// w7_buttons_tests' must-fail: the kind lists nothing.
bool g_mutant_script_placed_adapter_off = false;

namespace {

class ScriptPlacedButtonAdapter final : public EntityAdapter {
public:
    std::string_view kind() const override { return "script_placed_button"; }
    std::string_view summary() const override {
        return "Buttons that a script on an object above them shows and places when its menu opens. Such a button has no "
               "spot of its own: the viewport draws it where the file leaves it, not where the game puts it, and the "
               "game at rest, the bake and the export leave it out. object is the button (an object id), label what "
               "the Scene list calls it, placed_by_script the script's name, script_object the object that runs it. shown false folds it out of "
               "the viewport, as View > Script-placed buttons and the eye in the Scene list do (view state, not part of "
               "the map).";
    }
    std::vector<FieldDescriptor> kind_fields() const override {
        return {text("object", "the button itself; fixed"), text("label", "the object's own name and kind decide it"),
                text("placed_by_script", "the script on script_object decides it"),
                text("script_object", "the nearest object above the button that runs a script"), shown_field()};
    }
    std::vector<std::string_view> written_labels() const override { return {"shown"}; }

    void enumerate(const EntityScope& scope, const std::function<bool(Entity&&)>& emit) const override {
        if (scope.shell == nullptr || scope.snap == nullptr) return;
        refresh(*scope.shell);
        if (by_actor_.empty() || g_mutant_script_placed_adapter_off) return;
        handles_.clear();
        std::vector<Entity> found;
        for (u32 i = 0; i < scope.snap->size(); ++i) {
            const ActorRow& row = scope.snap->row(i);
            if (script_actors_.contains(static_cast<u32>(row.id))) handles_[static_cast<u32>(row.id)] = row.handle;
            const auto button = by_actor_.find(static_cast<u32>(row.id));
            if (button == by_actor_.end() || (!scope.unscoped && !scope.has_actor(row.id))) continue;
            Entity e;
            e.id = "script_placed:" + row.handle, e.pos = centre(row.bounds), e.region = row.region;
            e.key = {i, static_cast<u64>(row.id), button->second};
            found.push_back(std::move(e));
        }
        for (Entity& e : found)
            if (!emit(std::move(e))) return;
    }

    FieldRead read(const EntityScope& scope, const Entity& e, const FieldDescriptor& d) const override {
        FieldRead r;
        if (scope.shell == nullptr || scope.snap == nullptr || e.key[0] >= scope.snap->size()) return r;
        const ActorRow& row = scope.snap->row(static_cast<u32>(e.key[0]));
        const auto      button = by_actor_.find(static_cast<u32>(row.id));
        if (static_cast<u64>(row.id) != e.key[1] || button == by_actor_.end()) return r;
        const render::ScriptPlacedButton& placed = buttons_[button->second];
        if (d.label == "object") r.value = Json(row.handle);
        else if (d.label == "label") {
            const model::Document& doc = scope.shell->session().document();
            if (placed.actor < doc.actors.size()) r.value = Json(ui::object_ref_label(doc, doc.actors[placed.actor], scope.shell->session().names()));
        }
        else if (d.label == "placed_by_script") {
            const model::Document& doc = scope.shell->session().document();
            r.value = Json(placed.script_actor < doc.actors.size() ? ui::script_name_on(doc, doc.actors[placed.script_actor].id, placed.script)
                                                                   : ui::script_display_name(doc, placed.script));
        }
        else if (d.label == "shown") r.value = Json(!scope.shell->visibility().hidden_tree.contains(static_cast<u32>(row.id)));
        else if (d.label == "script_object") {
            const auto handle = handles_.find(script_actor_ids_[button->second]);
            if (handle != handles_.end()) r.value = Json(handle->second);
        }
        return r;
    }

    Status write(OpContext& ctx, const Entity& e, const Json& fields) const override {
        Status status;
        for (std::size_t i = 0; fields.is_object() && i < fields.keys().size(); ++i) {
            if (fields.keys()[i] != "shown")
                status.add(agent_error("E_FIELD_UNKNOWN", "script_placed_button: only shown can be set, not " + fields.keys()[i], {}));
            else if (!fields.items()[i].is_bool())
                status.add(agent_error("E_FIELD_TYPE", "script_placed_button: shown is true or false", {}));
        }
        if (!status.ok() || ctx.dry_run || !fields.is_object() || !fields["shown"].is_bool()) return status;   // view state: no undo step
        const ActorId button{static_cast<u32>(e.key[1])};
        ui::set_actors_hidden(ctx.shell, {&button, 1}, !fields["shown"].as_bool());
        return status;
    }

private:
    static FieldDescriptor text(std::string label, std::string why) {
        FieldDescriptor d;
        d.label = std::move(label), d.type = FieldType::Text, d.why_readonly = std::move(why);
        return d;
    }
    static FieldDescriptor shown_field() {
        FieldDescriptor d;
        d.label = "shown", d.type = FieldType::Bool, d.editable = true;
        return d;
    }
    static Vec3 centre(const Aabb& box) { return {(box.lo.x + box.hi.x) * 0.5f, (box.lo.y + box.hi.y) * 0.5f, (box.lo.z + box.hi.z) * 0.5f}; }

    // One document scan per edit, however many finds and reads follow.
    void refresh(const ui::EditorController& controller) const {
        if (controller_ == &controller && generation_ == controller.document_generation() && edits_ == controller.edit_revision()) return;
        controller_ = &controller, generation_ = controller.document_generation(), edits_ = controller.edit_revision();
        by_actor_.clear(), script_actors_.clear(), script_actor_ids_.clear(), handles_.clear();
        const model::Document& doc = controller.session().document();
        buttons_ = render::script_placed_buttons(doc);
        for (std::size_t i = 0; i < buttons_.size(); ++i) {
            by_actor_.emplace(static_cast<u32>(doc.actors[buttons_[i].actor].id), i);
            script_actor_ids_.push_back(static_cast<u32>(doc.actors[buttons_[i].script_actor].id));
            script_actors_.emplace(script_actor_ids_.back(), i);
        }
    }

    mutable const ui::EditorController*             controller_{};
    mutable u64                                     generation_{}, edits_{};
    mutable std::vector<render::ScriptPlacedButton> buttons_;
    mutable std::unordered_map<u32, std::size_t>    by_actor_;        // the button's ActorId -> its entry
    mutable std::unordered_map<u32, std::size_t>    script_actors_;   // ActorIds of the objects that run the scripts
    mutable std::vector<u32>                        script_actor_ids_;   // parallel to buttons_
    mutable std::unordered_map<u32, std::string>    handles_;         // the script objects' handles in the last snapshot walked
};

const bool registered = [] {
    register_entity_adapter(std::make_unique<ScriptPlacedButtonAdapter>());
    return true;
}();

}  // namespace
}  // namespace echo::agent
