// An edited copy of a game particle effect (PARTICLES §3.7, A1), made by the Effect card's "Edit this effect's look"
// buttons: a part of Details, and the old layout's Effect panel. The pickers list what the game's effects use; the input
// defaults are the effect's own. Every commit is one History step through ui::particle_fork, as the agent's effect_recipe.
#include "ui_kit.hpp"
#include "details_sections.hpp"
#include "panels.hpp"
#include "shell.hpp"
#include "theme.hpp"

#include <echo/document-model/particle_params.hpp>
#include <ui/controller.hpp>
#include <ui/particle_fork.hpp>
#include <ui/particle_parts.hpp>

#include <imgui.h>

#include <algorithm>
#include <cstdio>
#include <set>
#include <string>
#include "kit_imgui.hpp"

namespace echo::shell {
namespace {

struct PanelState {
    std::string refusal;
    u64         refused_for{};
};
PanelState& state() {
    static PanelState s;
    return s;
}

void note(const Status& s, u64 fork) {
    state().refusal = s.ok() || s.diagnostics().empty() ? std::string() : s.diagnostics().front().message;
    state().refused_for = fork;
}

std::string effect_label(const importers::EffectCatalog* catalog, u64 key) {
    const importers::StockEffect* e = catalog ? catalog->find(key) : nullptr;
    return e ? e->label : kit::IdName(key);
}

// One picker row: the current key, then every key the game's effects use in that role.
template <class Pick>
void picker(const char* id, u64 current, const std::vector<u64>& choices, bool enabled, const char* locked_why, Pick&& pick) {
    kit::BeginDisabled(!enabled, "why.effect.not_editable");
    if (kit::BeginCombo(kit::label(id), kit::opt_text(kit::IdName(current).c_str()))) {
        for (std::size_t i = 0; i < choices.size(); ++i) {
            const u64 k = choices[i];
            ImGui::PushID(static_cast<int>(i));   // two effects can share a name
            if (kit::Selectable(kit::label(kit::IdName(k).c_str()), k == current) && k != current) pick(k);
            ImGui::PopID();
        }
        ImGui::EndCombo();
    }
    kit::EndDisabled();
    if (!enabled && locked_why && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) kit::SetTooltip(kit::format("%s", locked_why));
}

void draw_copy(Shell& s, u64 target) {
    ui::EditorController& c = s.controller;
    const model::ParticleEffectEditBody body = *ui::effect_fork_body(c.document(), target);   // a pick below replaces it
    const std::shared_ptr<const importers::EffectCatalog> catalog = ui::effect_catalog();
    const importers::StockEffect* base = catalog ? catalog->find(static_cast<u64>(body.base)) : nullptr;
    const std::size_t             users = ui::emitters_playing(c.document(), target).size();
    kit::TextWrapped(kit::format("Made from %s. %s", effect_label(catalog.get(), static_cast<u64>(body.base)).c_str(),
                                 users == 1 ? "One effect in the map uses it." : (std::to_string(users) + " effects in the map use it and change together.").c_str()));
    if (base == nullptr) {
        const std::string why = ui::effect_catalog_unavailable();
        kit::TextWrapped(kit::format("%s", why.empty() ? "The game's effect list does not hold the effect it was made from." : why.c_str()));
        return;
    }
    std::set<u64> textures, graphs;
    for (const importers::StockEffect& e : catalog->all()) {
        textures.insert(e.textures.begin(), e.textures.end());
        graphs.insert(e.graphs.begin(), e.graphs.end());
    }
    const std::vector<u64> texture_choices(textures.begin(), textures.end()), graph_choices(graphs.begin(), graphs.end());
    const auto swapped = [](const std::vector<std::pair<u32, Symbol64>>& rows, u32 row, u64 stock) {
        const auto at = std::ranges::find(rows, row, &std::pair<u32, Symbol64>::first);
        return at != rows.end() ? static_cast<u64>(at->second) : stock;
    };
    std::string id;
    if (!base->textures.empty() && kit::TreeNodeEx(kit::label("Pictures##effect"), ImGuiTreeNodeFlags_DefaultOpen | ImGuiTreeNodeFlags_SpanAvailWidth)) {
        const std::string lock = ui::fork_texture_lock(c, body);
        for (u32 i = 0; i < base->textures.size(); ++i) {
            id = "Picture " + std::to_string(i + 1) + "##fxtex" + std::to_string(i);
            picker(id.c_str(), swapped(body.textures, i, base->textures[i]), texture_choices, lock.empty() && base->table_verified[1], lock.c_str(),
                   [&](u64 k) { note(ui::set_fork_texture(c, target, i, k), target); });
        }
        ImGui::TreePop();
    }
    if (!base->graphs.empty() && kit::TreeNodeEx(kit::label("Movement##effect"), ImGuiTreeNodeFlags_DefaultOpen | ImGuiTreeNodeFlags_SpanAvailWidth)) {
        for (u32 i = 0; i < base->graphs.size(); ++i) {
            id = "Part " + std::to_string(i + 1) + "##fxgraph" + std::to_string(i);
            picker(id.c_str(), swapped(body.graphs, i, base->graphs[i]), graph_choices, base->table_verified[0],
                   "This effect's list of movements could not be read, so it can't be changed.",
                   [&](u64 k) { note(ui::set_fork_graph(c, target, i, k), target); });
        }
        ImGui::TreePop();
    }
    if (!base->defaults.empty() && kit::TreeNodeEx(kit::label("Values##effect"), ImGuiTreeNodeFlags_DefaultOpen | ImGuiTreeNodeFlags_SpanAvailWidth)) {
        kit::BeginDisabled(!base->d4_verified, "why.effect.unverified");
        for (const model::particle::EffectParam& stock : base->defaults) {
            const auto own = std::ranges::find(body.defaults, stock.name, &model::particle::EffectParam::name);
            model::particle::EffectParam value = own != body.defaults.end() ? *own : stock;
            const auto named = std::ranges::find(base->params, stock.name, &importers::EffectParamName::name);
            const std::string label = named != base->params.end() ? named->label : kit::IdName(static_cast<u64>(stock.name));
            const int lanes = stock.type == model::particle::ParamType::Unknown ? 0 : static_cast<int>(stock.type) + 1;
            if (lanes == 0) {
                kit::TextDisabled(kit::format("%s: stored with a type the editor does not know; kept as is.", label.c_str()));
                continue;
            }
            id = label + "##fxin" + kit::IdName(static_cast<u64>(stock.name));
            // The map takes the value on release, so a drag keeps its own until then.
            static std::pair<ImGuiID, std::array<f32, 4>> dragged;
            const ImGuiID                                 item = ImGui::GetID(id.c_str());
            if (dragged.first == item) value.v = dragged.second;
            kit::DragScalarN(kit::label(id.c_str()), ImGuiDataType_Float, value.v.data(), lanes, 0.01f);
            if (ImGui::IsItemDeactivatedAfterEdit()) note(ui::set_fork_default(c, target, value), target);
            if (ImGui::IsItemActive()) dragged = {item, value.v};
            else if (dragged.first == item) dragged = {};
        }
        kit::EndDisabled();
        if (!base->d4_verified) kit::TextWrapped("This effect's own values could not be read, so they can't be changed.");
        ImGui::TreePop();
    }
    if (state().refused_for == target && !state().refusal.empty()) kit::TextWrapped(kit::format("%s", state().refusal.c_str()));
}

void draw_effect(Shell& s) {
    const model::Document& doc = s.controller.document();
    std::vector<u64> forks;
    for (const model::Resource& r : doc.resources) {
        if (r.kind == model::ResourceKind::ParticleEffectEdit) forks.push_back(static_cast<u64>(r.name));
    }
    if (forks.empty()) {
        kit::EmptyState(nullptr, "No edited effects yet", "Select an emitter and use \"Edit this effect's look\" on its Effect card.");
        return;
    }
    u64 target = ui::effect_editor_target();
    if (std::ranges::find(forks, target) == forks.end()) target = forks.front();
    const auto title = [&](u64 k) {
        const model::ParticleEffectEditBody* b = ui::effect_fork_body(doc, k);
        return b && b->label ? *b->label : kit::IdName(k);
    };
    if (forks.size() > 1 && kit::BeginCombo(kit::label("Effect##fork"), kit::opt_text(title(target).c_str()))) {
        for (u64 k : forks) {
            if (kit::Selectable(kit::label((title(k) + "##" + kit::IdName(k)).c_str()), k == target)) ui::open_effect_editor(k);
        }
        ImGui::EndCombo();
    } else if (forks.size() == 1) {
        kit::TextUnformatted(kit::text(title(target).c_str()));
    }
    if (ui::effect_fork_body(doc, target) != nullptr) draw_copy(s, target);
}

const PanelRegistration kEffectPanel{{
    .id = "Effect",
    .title = "Effect",
    .icon = ICON_LC_SPARKLES,
    .slot = DockSlot::Right,
    .order = 6,
    .body = draw_effect,
    .starts_closed = true,
}};

const bool kOpener = (ui::set_effect_editor_opener([] { show_panel("Effect"); }), true);

}  // namespace

void draw_effect_copy(Shell& s, ActorId id) {
    const model::Actor* actor = model::find_actor(s.controller.document(), id);
    if (actor == nullptr) return;
    for (const model::ComponentInstance& part : actor->components) {
        const std::optional<u64> played = model::particle::is_particle(part) ? ui::played_effect(part) : std::nullopt;
        if (!played || ui::effect_fork_body(s.controller.document(), *played) == nullptr) continue;
        kit::SubHeading("Your own version");
        return draw_copy(s, *played);
    }
}

}  // namespace echo::shell
