#include <ui/prop_models.hpp>

#include <algorithm>
#include <unordered_set>

#include <echo/codecs/emitters.hpp>
#include <ui/views.hpp>

namespace echo::ui {
namespace {

Status refusal(std::string code, std::string message) {
    Status status;
    status.add({Severity::Blocking, std::move(code), std::move(message), {}, {}});
    return status;
}

// A gesture refused after it ran is undone, then dropped, so the history reads as if it never happened.
void take_back(EditorController& c, std::size_t depth) {
    if (c.session().commands().undo_depth() <= depth) return;
    c.undo();
    c.session().commands().discard_redo();
}

}  // namespace

std::vector<PropModel> prop_models(const EditorController& c) {
    std::unordered_set<u64> meshes;
    for (const model::Resource& r : c.document().resources) {
        if (r.kind == model::ResourceKind::Mesh) meshes.insert(static_cast<u64>(r.name));
    }
    std::vector<PropModel> out;
    for (const ImportSource& source : c.import_sources()) {
        if (source.meshes.empty() || !std::ranges::all_of(source.meshes, [&](u64 m) { return meshes.contains(m); })) continue;
        out.push_back({source.name, source.meshes});
    }
    return out;
}

std::optional<PropModel> find_prop_model(const EditorController& c, std::string_view name) {
    for (PropModel& m : prop_models(c)) {
        if (m.name == name) return std::move(m);
    }
    return std::nullopt;
}

std::optional<ActorId> prop_actor(const model::Document& doc, std::span<const ActorId> ids) {
    for (const ActorId id : ids) {
        const model::Actor* actor = model::find_actor(doc, id);
        if (actor != nullptr && actor_model_asset(*actor) != 0) return id;
    }
    return std::nullopt;
}

Status place_prop(EditorController& c, const PropPlacement& p, ActorId* placed) {
    if (p.model.meshes.empty()) {
        return refusal("UI.PROP.NO_MODEL", "Choose a model for the prop. Import one in Library > Mine first.");
    }
    const std::size_t depth = c.session().commands().undo_depth();
    Status status = c.place_import_instance(p.model.meshes, p.model.name, p.at);
    if (!status.ok()) {
        take_back(c, depth);
        return status;
    }
    const std::vector<ActorId> parts(c.selection().actors().begin(), c.selection().actors().end());
    const std::optional<ActorId> drawn = prop_actor(c.document(), parts);
    if (!drawn) {
        take_back(c, depth);
        return refusal("UI.PROP.NOT_PLACED", p.model.name + " was not placed, so no prop was made.");
    }
    const Status finished = c.finish_placed_prop(*drawn, parts, p.components, p.shape, p.label);
    for (const Diagnostic& d : finished.diagnostics()) status.add(d);
    if (!finished.ok()) {
        take_back(c, depth);
        return status;
    }
    if (placed != nullptr) *placed = *drawn;
    return status;
}

Status make_prop_with_model(EditorController& c, ActorId id, const PropModel& model, codecs::CollisionShape shape,
                            std::span<const CsNameHash> components, std::string label) {
    if (model.meshes.size() != 1) {
        return refusal("UI.PROP.PARTS", model.name + " has " + std::to_string(model.meshes.size())
                                            + " parts, and a static prop draws one model. Place it as a new prop instead.");
    }
    const model::Actor* actor = model::find_actor(c.document(), id);
    if (actor == nullptr) return refusal("UI.EDIT.NO_ACTOR", "The object is no longer in the level.");
    const auto row = std::ranges::find_if(actor->components, [](const model::ComponentInstance& comp) {
        return comp.system == codecs::static_instance_system();
    });
    if (row == actor->components.end()) {
        return refusal("UI.PROP.NOT_STATIC", "This object draws no static model, so it cannot change to " + model.name + ".");
    }
    return c.swap_static_model_as_prop(id, row->instance_name, model.meshes.front(), components, shape, std::move(label));
}

}  // namespace echo::ui
