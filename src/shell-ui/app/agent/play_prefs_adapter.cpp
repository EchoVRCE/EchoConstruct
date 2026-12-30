// The `play_preferences` entity: Preferences > Play and Export, Bake and Experimental switches. Registered here,
// beside entity_adapters.cpp, the same way that file registers `preferences`.
#include <array>
#include <memory>
#include <string>
#include <string_view>

#include <ui/play_preference.hpp>

#include "agent/entity_registry.hpp"
#include "agent/json_util.hpp"
#include "agent/op_registry.hpp"

namespace echo::agent {
namespace {

struct PlayPrefField {
    std::string_view label;
    ui::PlayPref     pref;
};
constexpr std::array<PlayPrefField, ui::kPlayPrefCount> kFields{{
    {"bake_before_play", ui::PlayPref::BakeBeforePlay},
    {"full_rebake_on_export", ui::PlayPref::FullRebakeOnExport},
    {"allow_unbaked_movables", ui::PlayPref::AllowUnbakedMovables},
    {"check_game_version", ui::PlayPref::CheckGameVersion},
}};

const PlayPrefField* find_field(std::string_view label) {
    for (const PlayPrefField& f : kFields)
        if (f.label == label) return &f;
    return nullptr;
}

class PlayPreferencesAdapter final : public EntityAdapter {
public:
    std::string_view kind() const override { return "play_preferences"; }
    std::string_view summary() const override {
        return "The editor's Play, Bake and Experimental preferences (one entity, id play_preferences), as Preferences "
               "shows them: bake_before_play (Play bakes the lighting first), full_rebake_on_export, "
               "allow_unbaked_movables (Experimental: imported models without a bake may move) and check_game_version "
               "(false is Experimental's \"Don't check the game version\"). Saved at once; not part of the map.";
    }
    std::vector<FieldDescriptor> kind_fields() const override {
        std::vector<FieldDescriptor> out;
        for (const PlayPrefField& f : kFields) {
            FieldDescriptor d;
            d.label = std::string(f.label);
            d.type = FieldType::Bool;
            d.editable = true;
            out.push_back(std::move(d));
        }
        return out;
    }
    void enumerate(const EntityScope& scope, const std::function<bool(Entity&&)>& emit) const override {
        if (!scope.unscoped) return;
        Entity e;
        e.id = "play_preferences";
        emit(std::move(e));
    }
    FieldRead read(const EntityScope&, const Entity&, const FieldDescriptor& d) const override {
        FieldRead r;
        if (const auto label = d.label.text_form())   // play preferences are named in text
            if (const PlayPrefField* f = find_field(*label)) r.value = Json(ui::play_pref(f->pref));
        return r;
    }
    Status write(OpContext& ctx, const Entity&, const Json& fields) const override {
        Status status;
        for (std::size_t i = 0; fields.is_object() && i < fields.keys().size(); ++i) {
            if (find_field(fields.keys()[i]) == nullptr) {
                status.add(agent_error("E_FIELD_UNKNOWN", "play_preferences: no field " + fields.keys()[i] +
                                                              "; the fields are bake_before_play, full_rebake_on_export, "
                                                              "allow_unbaked_movables and check_game_version", {}));
            } else if (!fields.items()[i].is_bool()) {
                status.add(agent_error("E_FIELD_RANGE", "play_preferences: " + fields.keys()[i] + " is true or false", {}));
            }
        }
        if (!status.ok() || ctx.dry_run) return status;   // not a document edit: the batch's rollback cannot revert it
        for (std::size_t i = 0; i < fields.keys().size(); ++i)
            ui::request_play_pref(find_field(fields.keys()[i])->pref, fields.items()[i].as_bool());
        return status;
    }
    std::vector<std::string_view> written_labels() const override {
        return {"bake_before_play", "full_rebake_on_export", "allow_unbaked_movables", "check_game_version"};
    }
};

const bool registered = [] {
    register_entity_adapter(std::make_unique<PlayPreferencesAdapter>());
    return true;
}();

}  // namespace
}  // namespace echo::agent
