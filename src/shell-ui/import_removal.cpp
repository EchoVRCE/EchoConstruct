#include <ui/import_removal.hpp>

#include <algorithm>
#include <string>
#include <vector>

#include <ui/controller.hpp>
#include <ui/views.hpp>
#include <ui/object_names.hpp>
#include <echo/persistence/minted_name.hpp>

namespace echo::ui {

namespace {

std::string quoted_list(const std::vector<std::string>& names) {
    std::string out;
    for (std::size_t i = 0; i < names.size(); ++i) {
        out += (i == 0 ? "" : i + 1 == names.size() ? " and " : ", ") + ("\"" + names[i] + "\"");
    }
    return out;
}

}  // namespace

// The objects the user cannot see are named, since a bare count would send them looking in an empty viewport.
std::optional<std::string> import_in_use_reason(const EditorController& c, std::string_view model_name) {
    const auto source = std::ranges::find(c.import_sources(), model_name, &ImportSource::name);
    if (source == c.import_sources().end()) return "No imported model is called \"" + std::string(model_name) + "\".";
    if (!c.session().is_open()) return std::string("Open the project first.");
    const ActorVisibility&   eye = c.visibility();
    std::size_t              users = 0;
    std::vector<std::string> hidden;
    for (const model::Actor& a : c.document().actors) {
        const u64 model = actor_model_asset(a);
        if (model == 0 || std::ranges::find(source->meshes, model) == source->meshes.end()) continue;
        ++users;
        if (!a.visible || eye.hidden_tree.contains(static_cast<u32>(a.id))) {
            hidden.push_back(shown_object_name(a));
        }
    }
    if (users == 0) return std::nullopt;
    std::string reason = "Used by " + std::to_string(users) + (users == 1 ? " object" : " objects");
    if (hidden.size() == users) {
        reason = "Used by " + std::to_string(users) + (users == 1 ? " hidden object, " : " hidden objects, ") + quoted_list(hidden);
    } else if (!hidden.empty()) {
        reason += ", " + std::to_string(hidden.size()) + " of them hidden (" + quoted_list(hidden) + ")";
    }
    return reason + ". Delete " + (users == 1 ? "it" : "them") + " first" + (hidden.empty() ? "" : "; the Scene list shows hidden objects too") + ".";
}

Status remove_import(EditorController& c, std::string_view model_name) {
    if (const std::optional<std::string> in_use = import_in_use_reason(c, model_name)) {
        return Status({{Severity::Blocking, "IMP.REMOVE.IN_USE", *in_use, std::string(model_name), {}}});
    }
    return c.remove_import(model_name);
}

}  // namespace echo::ui
