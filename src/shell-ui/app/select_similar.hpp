#pragma once
#include <algorithm>
#include <span>
#include <unordered_set>
#include <vector>

#include <echo/document-model/document.hpp>
#include <ui/views.hpp>

namespace echo::shell {

struct Shell;

// Edit > Select similar: every object of the open level like one already selected. Own level only; the
// level's other levels are read-only and only counted.
void        select_similar(Shell&);
const char* select_similar_unavailable_reason(const Shell&);   // nullptr = available

// --view-mutant similar-layers: other levels' matches join the selection, so select.similar.own.level must fail.
inline bool g_mutant_similar_layers = false;

struct SimilarObjects {
    std::vector<ActorId> own;                // objects of `level`, the selection's own included
    u32                  in_other_levels{};  // matches in the other levels, which cannot be selected
};

// Like = draws a model one selected object draws or, for an object that draws none, has exactly one selected
// object's set of components. A mixed selection selects the union. Inline so the assistant's select.similar
// (agent library, no app code) and the menu share one rule.
inline SimilarObjects similar_objects(const model::Document& level, std::span<const ActorId> selection,
                                      std::span<const model::Document* const> other_levels = {}) {
    const auto systems_of = [](const model::Actor& actor) {
        std::vector<CsNameHash> systems;
        systems.reserve(actor.components.size());
        for (const model::ComponentInstance& c : actor.components) systems.push_back(c.system);
        std::ranges::sort(systems);
        systems.erase(std::unique(systems.begin(), systems.end()), systems.end());
        return systems;
    };
    std::unordered_set<u64>              models;
    std::vector<std::vector<CsNameHash>> component_sets;
    for (ActorId id : selection) {
        const model::Actor* actor = model::find_actor(level, id);
        if (actor == nullptr) continue;
        if (const u64 model = ui::actor_model_asset(*actor)) {
            models.insert(model);
            continue;
        }
        std::vector<CsNameHash> systems = systems_of(*actor);
        if (!systems.empty() && std::ranges::find(component_sets, systems) == component_sets.end()) {
            component_sets.push_back(std::move(systems));
        }
    }
    const auto like = [&](const model::Actor& actor) {
        if (const u64 model = ui::actor_model_asset(actor)) return models.contains(model);
        return !component_sets.empty() && std::ranges::find(component_sets, systems_of(actor)) != component_sets.end();
    };
    SimilarObjects found;
    for (const model::Actor& actor : level.actors) {
        if (like(actor)) found.own.push_back(actor.id);
    }
    for (const model::Document* other : other_levels) {
        if (other == nullptr) continue;
        for (const model::Actor& actor : other->actors) {
            if (!like(actor)) continue;
            if (g_mutant_similar_layers) found.own.push_back(actor.id);
            else ++found.in_other_levels;
        }
    }
    return found;
}

}  // namespace echo::shell
