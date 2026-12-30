// FW-GUIDE (design 3.5): the non-modal "Finish setting up <kind>" strip a placement opens for the kind's Pick needs,
// and --selftest-fw-guide.
#include <chrono>
#include <cstdio>
#include <algorithm>
#include <array>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include <imgui.h>
#include <imgui_internal.h>

#include <ui/controller.hpp>
#include <ui/finding_producers.hpp>
#include <ui/object_needs.hpp>
#include <ui/views.hpp>
#include <ui/volume_kinds.hpp>

#include "add_catalog.hpp"
#include "alloc_counter.hpp"
#include "object_templates.hpp"
#include "selftest_registry.hpp"
#include "shell.hpp"
#include "ui_kit.hpp"
#include "kit_imgui.hpp"

namespace echo::shell {

namespace {

namespace needs = ui::needs;

struct Strip {
    bool                                open{};
    ActorId                             actor{};
    std::string                         title;   // "Finish setting up Trigger###needs_strip"
    std::string                         kind;    // "trigger": names the object when it has no name of its own
    std::vector<const needs::NeedRule*> picks;
    std::size_t                         step{};
    std::vector<std::string>            choices;
    u64                                 revision{~0ull};
    char                                text[128]{};
};
Strip g_strip;

struct PlacementWatch {
    u64         revision{~0ull};
    u64         serial{};
    std::size_t actors{};
};
PlacementWatch g_watch;

needs::NeedState state_of(Shell& s, const model::Actor& actor, const needs::NeedRule& rule) {
    const ui::ProducerContext session = ui::producer_context(s.controller);
    const needs::NeedContext  ctx = needs_context(s.controller.document(), session, {}, nullptr);
    for (const needs::NeedResult& r : needs::evaluate(needs::editor_registry(), ctx, actor))
        if (r.rule == &rule) return r.state;
    return needs::NeedState::Met;
}

void close_strip() { g_strip = Strip{}; }

// Never a raw id: its own name, else its recovered name, else "the new <kind>".
std::string subject_name(Shell& s, const model::Actor& actor) {
    if (!actor.name.empty()) return actor.name;
    ui::ActorLabel label = ui::actor_label_of(actor, s.session().names());
    if (label.source != ui::LabelSource::Hash) return std::move(label.text);
    return "the new " + g_strip.kind;
}

// Skips the steps already met; closes when none is left. Runs once per document change, not per frame.
void settle(Shell& s) {
    if (g_strip.revision == s.doc_revision + s.controller.edit_revision()) return;
    g_strip.revision = s.doc_revision + s.controller.edit_revision();
    const model::Actor* actor = model::find_actor(s.controller.document(), g_strip.actor);
    if (actor == nullptr) return close_strip();
    while (g_strip.step < g_strip.picks.size() && state_of(s, *actor, *g_strip.picks[g_strip.step]) != needs::NeedState::Unmet)
        ++g_strip.step;
    if (g_strip.step >= g_strip.picks.size()) {
        const std::size_t left = static_cast<std::size_t>(std::ranges::count_if(
            g_strip.picks, [&](const needs::NeedRule* rule) { return state_of(s, *actor, *rule) == needs::NeedState::Unmet; }));
        if (left == 0) log(s, LogLevel::Success, subject_name(s, *actor) + " is set up.");
        else log(s, LogLevel::Info, std::to_string(left) + (left == 1 ? " need is" : " needs are") + " left to set up on "
                                        + subject_name(s, *actor) + "; Details lists them.");
        return close_strip();
    }
    g_strip.choices = need_choices(*actor, *g_strip.picks[g_strip.step]);
    g_strip.text[0] = '\0';
}

void pick(Shell& s, std::string value) {
    const Status status = fix_need_for(s, std::span<const ActorId>(&g_strip.actor, 1), *g_strip.picks[g_strip.step], std::move(value));
    for (const Diagnostic& d : status.diagnostics()) log(s, log_level(d), d.message);
}

void draw_strip_body(Shell& s) {
    const needs::NeedRule& rule = *g_strip.picks[g_strip.step];
    kit::TextDisabled(kit::format("Step %zu of %zu", g_strip.step + 1, g_strip.picks.size()));
    kit::TextWrapped(kit::format("%s", rule.sentence.c_str()));
    if (!g_strip.choices.empty()) {
        for (const std::string& choice : g_strip.choices)
            if (need_button("Set to", choice, 0, choice, kit::Kind::Tertiary)) pick(s, choice);
    } else {
        kit::SearchField("##strip_pick", g_strip.text, sizeof g_strip.text, "Type its name");
        ImGui::SameLine();
        if (kit::Button("Set##strip", kit::Kind::Primary, kit::Size::Sm) && g_strip.text[0] != '\0') pick(s, g_strip.text);
    }
    if (kit::Button("Skip##strip", kit::Kind::Tertiary, kit::Size::Sm)) {
        ++g_strip.step;
        g_strip.revision = ~0ull;
    }
    ImGui::SameLine();
    if (kit::Button("Done##strip", kit::Kind::Secondary, kit::Size::Sm)) close_strip();
}

}  // namespace

void open_setup_strip(Shell& s, ActorId id) {
    const model::Actor* actor = model::find_actor(s.controller.document(), id);
    if (actor == nullptr) return;
    const ui::ProducerContext session = ui::producer_context(s.controller);
    const needs::NeedContext  ctx = needs_context(s.controller.document(), session, {}, nullptr);
    std::vector<const needs::NeedRule*> picks;
    for (const needs::NeedResult& r : needs::evaluate(needs::editor_registry(), ctx, *actor))
        if (r.rule->fix == needs::FixKind::Pick && r.state == needs::NeedState::Unmet) picks.push_back(r.rule);
    if (picks.empty()) return;
    const ObjectKind* found = requirements_for(picks.front()->kind);
    g_strip = Strip{};
    g_strip.open = true;
    g_strip.actor = id;
    g_strip.picks = std::move(picks);
    g_strip.kind = found != nullptr ? found->name : std::string("object");
    std::ranges::transform(g_strip.kind, g_strip.kind.begin(),
                           [](char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; });
    g_strip.title = "Finish setting up " + (found != nullptr ? found->name : std::string("the new object")) + "###needs_strip";
    settle(s);
}

namespace {

// A placement just finished: a new placement serial still open for joining, more objects than before, and one
// selected. Checked once per document change, whichever route placed it.
void watch_placements(Shell& s) {
    const u64 revision = s.doc_revision + s.controller.edit_revision();
    if (revision == g_watch.revision) return;
    g_watch.revision = revision;
    const u64         serial = s.controller.open_placement_serial();
    const std::size_t actors = s.controller.document().actors.size();
    const bool        placed = serial != 0 && serial != g_watch.serial && actors > g_watch.actors;
    if (serial != 0) g_watch.serial = serial;
    g_watch.actors = actors;
    if (!placed || g_setup_mutant == SetupMutant::StripNoHook) return;
    const auto selected = s.controller.selection().actors();
    if (selected.size() == 1) open_setup_strip(s, selected.front());
}

}  // namespace

void draw_setup_strip(Shell& s) {
    watch_placements(s);
    if (!g_strip.open) return;
    settle(s);
    if (!g_strip.open) return;
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(ImVec2(vp->WorkPos.x + vp->WorkSize.x * 0.5f, vp->WorkPos.y + vp->WorkSize.y - 24.f), ImGuiCond_Appearing, ImVec2(0.5f, 1.f));
    constexpr ImGuiWindowFlags kFlags = ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings
                                      | ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoDocking;
    if (g_setup_mutant == SetupMutant::StripModal) {
        ImGui::OpenPopup(g_strip.title.c_str());
        if (kit::BeginPopupModal(kit::label(g_strip.title.c_str()), &g_strip.open, kFlags)) {
            draw_strip_body(s);
            ImGui::EndPopup();
        }
        return;
    }
    // Esc leaves it wherever focus is, unless a text field or a popup takes the key.
    if (ImGui::IsKeyPressed(ImGuiKey_Escape, false) && !ImGui::GetIO().WantTextInput && !ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId))
        return close_strip();
    // Non-modal: the viewport, the Inspector and the rest of the editor keep working while it shows.
    if (kit::Begin(kit::label(g_strip.title.c_str()), &g_strip.open, kFlags)) draw_strip_body(s);
    ImGui::End();
}

namespace {

}  // namespace
}  // namespace echo::shell
