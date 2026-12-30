// The Game page's setup progress for the assistant: kind game_hub, one entity "game_hub", read only. Every edit
// the page and the Gamemode toolbar make is an existing op (create, mode.*, rules.set); this kind reads the same
// hub_status the page header shows.
#include <echo/document-model/gameplay.hpp>
#include <ui/controller.hpp>
#include <ui/gamemode_view.hpp>
#include <ui/session.hpp>

#include <ui/game_hub_steps.hpp>
#include "entity_registry.hpp"
#include "json_util.hpp"

namespace echo::agent {
namespace {

FieldDescriptor read_only(std::string label) {
    FieldDescriptor d;
    d.label = std::move(label);
    d.type = FieldType::Number;
    d.editable = false;
    d.why_readonly = "the Game page computes it from the mode and its findings";
    return d;
}

class GameHubAdapter final : public EntityAdapter {
public:
    std::string_view kind() const override { return "game_hub"; }
    std::string_view summary() const override {
        return "The Game page's 8 setup steps (id \"game_hub\"), as its header shows them: steps_done of 8 and to_fix, the "
               "mode findings to fix. Read only; fix them with the mode.* ops and create.";
    }
    std::vector<FieldDescriptor> kind_fields() const override { return {read_only("steps_done"), read_only("to_fix")}; }
    void enumerate(const EntityScope& scope, const std::function<bool(Entity&&)>& emit) const override {
        if (scope.shell == nullptr || !scope.shell->session().is_open()) return;
        Entity e;
        e.id = "game_hub";
        emit(std::move(e));
    }
    FieldRead read(const EntityScope& scope, const Entity&, const FieldDescriptor& d) const override {
        if (scope.shell == nullptr || !scope.shell->session().is_open()) return {};
        const ui::EditorController& c = *scope.shell;
        const ui::game_hub::HubStatus h = ui::game_hub::hub_status(ui::gamemode::gamemode_view(c, c.session().graphs().get()),
                                                                          model::gameplay::read_gameplay(c.document()));
        if (d.label == "steps_done") return {Json(h.done_count), {}, {}};
        if (d.label == "to_fix") return {Json(h.to_fix_total), {}, {}};
        return {};
    }
};

const bool registered = [] {
    register_entity_adapter(std::make_unique<GameHubAdapter>());
    return true;
}();

}  // namespace
}  // namespace echo::agent
