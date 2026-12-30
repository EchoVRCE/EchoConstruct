// FW-GUIDE (design 3.5): the Inspector's "What this object needs", the hierarchy badge and the Getting started
// count. Each reads one cached evaluation, rebuilt only when the document, the cached Problems run or the needs
// registry moves, so a steady frame evaluates nothing and allocates nothing.
#include <algorithm>
#include <chrono>
#include <format>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include <imgui.h>

#include <ui/controller.hpp>
#include <ui/finding_producers.hpp>
#include <ui/fix_catalog.hpp>
#include <ui/inspect.hpp>
#include <ui/object_needs.hpp>
#include <ui/preflight.hpp>

#include "alloc_counter.hpp"
#include "object_templates.hpp"
#include "panels.hpp"
#include "shell.hpp"
#include "theme.hpp"
#include "ui_kit.hpp"
#include "kit_imgui.hpp"
#include "validation_panel.hpp"

namespace echo::shell {

SetupMutant g_setup_mutant = SetupMutant::None;

namespace {

namespace needs = ui::needs;

// A built-in finding the need folds in, as Problems shows it: its own sentence and its own fix.
struct FoldedFinding {
    std::string                       code;       // the key that merges the targets' copies; never shown
    std::string                       sentence;   // the finding's message
    std::string                       fix_text;   // the fix's name in Problems, shown on hover
    std::vector<ui::PreflightFinding> fixes;      // each target's copy that carries a fix
    bool                              all_safe{true};   // every copy's fix is one Fix all safe takes
};

struct NeedRow {
    const needs::NeedRule*     rule{};
    needs::NeedState           state{};
    std::string                detail;
    bool                       one_click{};    // Fix / Fix for all N
    bool                       pick{};         // Choose... / Choose for all N
    bool                       open_panel{};   // Open <panel>
    std::vector<ActorId>       unmet;          // the targets the row's fix reaches
    std::vector<FoldedFinding> folded;
    std::vector<std::string>   choices;        // a Pick's named values; empty: typed
};

struct SectionCache {
    std::vector<ActorId> targets;
    u64                  revision{~0ull}, edits{~0ull}, rebuilds{~0ull}, registry{~0ull};
    std::vector<NeedRow> rows;
    std::string          summary;
    std::string          kinds_note;   // multi-select of objects that are not one kind
    std::size_t          n{};          // the targets the rows were built for
    NeedsSectionStats    stats;
};
SectionCache                 g_section;
Shell*                       g_section_shell{};
const needs::NeedRule*       g_picking{};
char                         g_pick_text[128]{};

struct BadgeCache {
    std::size_t          generation{~std::size_t{}};
    int                  frame{-1};
    std::vector<ActorId> blocking;   // sorted
    std::vector<ActorId> left;       // sorted: every object with an unmet Blocking or Warning need
};
BadgeCache g_badges;

const char* state_word(needs::NeedState s) {
    switch (s) {
        case needs::NeedState::Met: return "Done";
        case needs::NeedState::Unmet: return "Needed";
        case needs::NeedState::Unknown: return "Not checked";
    }
    return "";
}

kit::Tone state_tone(const NeedRow& row) {
    if (row.state == needs::NeedState::Met) return kit::Tone::Ok;
    if (row.state == needs::NeedState::Unknown) return kit::Tone::Neutral;
    return row.rule->severity == Severity::Blocking ? kit::Tone::Error : kit::Tone::Warn;
}

bool one_click(needs::FixKind fix) { return needs::auto_fixable(fix) || fix == needs::FixKind::PlaceKit; }

std::string fix_name(const ui::PreflightFinding& f) {
    return !f.fix_label.empty() ? f.fix_label : ui_text_or("fix." + std::string(ui::preflight_fix_id(f.fix)), "Fix");
}

void fold(NeedRow& row, std::span<const ui::PreflightFinding> existing, const ui::ActorFindingIndex& index, ActorId target,
          const std::string& code) {
    for (u32 i : index.of(target)) {
        const ui::PreflightFinding& f = existing[i];
        if (f.code != code) continue;
        auto folded = std::ranges::find(row.folded, code, &FoldedFinding::code);
        if (folded == row.folded.end()) {
            row.folded.push_back({.code = code, .sentence = f.message});
            folded = row.folded.end() - 1;
        }
        if (f.fix == ui::PreflightFix::None) return;
        if (folded->fix_text.empty()) folded->fix_text = fix_name(f);
        folded->all_safe = folded->all_safe && ui::fix_is_safe(f.fix) && !ui::is_navigation_fix(f.fix);
        folded->fixes.push_back(f);
        return;
    }
}

}  // namespace

bool need_button(const char* stem, std::string_view subject, std::size_t count, std::string_view id, kit::Kind kind) {
    char text[192];
    const std::string_view gap = subject.empty() ? "" : " ";
    char* end = count > 0 ? std::format_to_n(text, sizeof text - 1, "{}{}{} {}##{}", stem, gap, subject, count, id).out
                          : std::format_to_n(text, sizeof text - 1, "{}{}{}##{}", stem, gap, subject, id).out;
    *end = '\0';
    return kit::Button(ui::shown_text(text), kind, kit::Size::Sm);
}

std::vector<std::string> need_choices(const model::Actor& actor, const needs::NeedRule& rule) {
    std::vector<std::string> out;
    const std::size_t dot = rule.subject.find('.');
    if (dot == std::string::npos) return out;
    const std::string_view type = std::string_view(rule.subject).substr(0, dot);
    std::string_view field = std::string_view(rule.subject).substr(dot + 1);
    field = field.substr(0, field.find('+'));
    for (const model::ComponentInstance& comp : actor.components) {
        const ui::inspect::ComponentEditor* editor = ui::inspect::editor_for(comp.system);
        if (editor == nullptr || editor->type_name != type) continue;
        for (const ui::inspect::FieldSpec& spec : editor->fields) {
            if (spec.field != field) continue;
            for (const ui::inspect::EnumItem& item : spec.items) out.emplace_back(item.label);
        }
    }
    return out;
}

void refresh_needs_section(Shell& s, std::span<const ActorId> targets) {
    g_section_shell = &s;
    const std::vector<ui::PreflightFinding>& existing =
        preflight_findings(s, ui::PreflightIntent::Export, s.session().export_map_name(), false);
    SectionCache& c = g_section;
    const u64 rebuilds = preflight_rebuilds();
    const u64 registry = needs::editor_registry().generation();
    if (std::ranges::equal(c.targets, targets) && c.revision == s.controller.document_generation() && c.edits == s.controller.content_revision()
        && c.rebuilds == rebuilds && c.registry == registry)
        return;
    c.targets.assign(targets.begin(), targets.end());
    c.revision = s.controller.document_generation();
    c.edits = s.controller.content_revision();
    c.rebuilds = rebuilds;
    c.registry = registry;
    c.rows.clear();
    c.summary.clear();
    c.kinds_note.clear();
    c.n = 0;
    ++c.stats.builds;
    if (targets.empty()) return;

    // The inputs the agent's `needs` and Problems use: the cached Export run, its index and the session's context.
    const ui::ActorFindingIndex index(existing);
    const ui::ProducerContext   session = ui::producer_context(s.controller);
    const needs::NeedContext    ctx = needs_context(s.controller.document(), session, existing, &index);
    std::vector<std::vector<needs::NeedResult>> per_target;
    std::vector<const model::Actor*>            actors;
    for (ActorId id : targets) {
        const model::Actor* actor = model::find_actor(s.controller.document(), id);
        if (actor == nullptr) continue;
        actors.push_back(actor);
        per_target.push_back(needs::evaluate(needs::editor_registry(), ctx, *actor));
    }
    if (per_target.empty()) return;

    const std::size_t n = per_target.size();
    c.n = n;
    std::size_t met = 0;
    for (const needs::NeedResult& lead : per_target.front()) {
        NeedRow row{.rule = lead.rule, .state = lead.state};
        std::size_t unknown = 0, present = 0;
        for (std::size_t t = 0; t < n; ++t) {
            const auto hit = std::ranges::find(per_target[t], lead.rule, &needs::NeedResult::rule);
            if (hit == per_target[t].end()) continue;
            ++present;
            if (hit->state == needs::NeedState::Unmet) row.unmet.push_back(actors[t]->id);
            if (hit->state == needs::NeedState::Unknown) ++unknown;
            for (const std::string& code : hit->existing_codes) fold(row, existing, index, actors[t]->id, code);
        }
        if (present != n) continue;   // not common to every selected object
        row.state = !row.unmet.empty() ? needs::NeedState::Unmet : unknown > 0 ? needs::NeedState::Unknown : needs::NeedState::Met;
        if (n == 1) row.detail = lead.detail;
        else if (!row.unmet.empty()) row.detail = "Needed on " + std::to_string(row.unmet.size()) + " of " + std::to_string(n) + " objects";
        else if (unknown > 0) row.detail = lead.detail;
        if (row.state == needs::NeedState::Met) ++met;
        row.one_click = !row.unmet.empty() && one_click(row.rule->fix);
        row.pick = !row.unmet.empty() && row.rule->fix == needs::FixKind::Pick;
        if (row.pick) row.choices = need_choices(*actors.front(), *row.rule);
        row.open_panel = !row.unmet.empty() && row.rule->fix == needs::FixKind::OpenPanel && !row.rule->fix_arg.empty();
        c.rows.push_back(std::move(row));
    }
    if (n > 1 && std::ranges::any_of(per_target, [&](const auto& r) { return r.size() != per_target.front().size(); })) {
        c.kinds_note = c.rows.empty()
                           ? "These objects are not all one kind and share no needs. Select objects of one kind to set them up together."
                           : "These objects are not all one kind, so only the needs they share are listed. Select objects of one kind to set them up together.";
    }
    if (!c.rows.empty()) c.summary = std::to_string(met) + " of " + std::to_string(c.rows.size()) + " done";
}

Status fix_need_for(Shell& s, std::span<const ActorId> ids, const needs::NeedRule& rule, std::optional<std::string> picked) {
    if (g_setup_mutant == SetupMutant::FixAllEach && ids.size() > 1) {
        Status status;
        for (ActorId id : ids)
            for (const Diagnostic& d : needs::apply_need_fixes(s.controller, std::span<const ActorId>(&id, 1), rule, picked).diagnostics())
                status.add(d);
        return status;
    }
    // The agent's needs.fix takes this same call: one undo step however many objects.
    return needs::apply_need_fixes(s.controller, ids, rule, std::move(picked));
}

namespace {

void report_fix(Shell& s, const Status& status, const needs::NeedRule& rule, std::size_t count) {
    for (const Diagnostic& d : status.diagnostics()) log(s, log_level(d), d.message);
    if (status.ok())
        log(s, LogLevel::Success, count == 1 ? "Fixed: " + rule.sentence + " Undo takes it back."
                                             : "Fixed on " + std::to_string(count) + " objects in one step: " + rule.sentence);
}

void pick_value(Shell& s, const NeedRow& row, std::string value) {
    report_fix(s, fix_need_for(s, row.unmet, *row.rule, std::move(value)), *row.rule, row.unmet.size());
    g_picking = nullptr;
}

void draw_picker(Shell& s, ui::inspect::ActorContext& ctx, const NeedRow& row) {
    ImGui::Indent();
    if (!row.choices.empty()) {
        for (const std::string& choice : row.choices)
            if (need_button("Set to", choice, 0, choice, kit::Kind::Tertiary)) pick_value(s, row, choice);
    } else {
        kit::SearchField("##need_pick", g_pick_text, sizeof g_pick_text, "Type its name");
        ImGui::SameLine();
        if (kit::Button("Set", kit::Kind::Primary, kit::Size::Sm) && g_pick_text[0] != '\0') pick_value(s, row, g_pick_text);
        if (row.rule->check == needs::Check::RefResolves) {
            ActorId picked{};
            if (ctx.pick_actor(picked)) {
                if (const model::Actor* a = model::find_actor(ctx.document(), picked))
                    pick_value(s, row, "actor:" + std::to_string(static_cast<u64>(a->nodeid)));
            }
        }
    }
    if (kit::Button("Cancel##need_pick", kit::Kind::Tertiary, kit::Size::Sm)) g_picking = nullptr;
    ImGui::Unindent();
}

// Problems' own fix route, so the Inspector, Problems and the agent's validate.fix make the same change.
void fix_folded(Shell& s, const FoldedFinding& folded) {
    Status status;
    if (folded.fixes.size() == 1) {
        status = apply_preflight_fix(s, folded.fixes.front());
    } else if (apply_safe_fixes(s, folded.fixes) == 0) {
        status.add(Diagnostic{Severity::Warning, "UI.NEEDS.FOLDED_FIX", "Nothing was fixed. Check map lists what is left.", {}, {}});
    }
    for (const Diagnostic& d : status.diagnostics()) log(s, log_level(d), d.message);
}

void draw_folded(Shell& s, const FoldedFinding& folded, bool locked) {
    ImGui::Indent();
    kit::TextWrapped(kit::format("%s", folded.sentence.c_str()));
    bool clicked = false;
    kit::BeginDisabled(locked, "why.object.locked");
    if (folded.fixes.size() == 1) clicked = need_button("Fix this", {}, 0, folded.code, kit::Kind::Secondary);
    else if (folded.fixes.size() > 1 && folded.all_safe) clicked = need_button("Fix this for all", {}, folded.fixes.size(), folded.code, kit::Kind::Secondary);
    kit::EndDisabled();
    if (!folded.fix_text.empty() && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) kit::SetTooltip(kit::format("%s", folded.fix_text.c_str()));
    if (folded.fixes.size() > 1 && !folded.all_safe)
        kit::DisabledReason("Fix each from Problems: these fixes are not safe to apply to every object at once.");
    if (clicked) fix_folded(s, folded);
    ImGui::Unindent();
}

void draw_rows(Shell& s, ui::inspect::ActorContext& ctx, const SectionCache& c) {
    if (!c.kinds_note.empty()) kit::TextWrapped(kit::format("%s", c.kinds_note.c_str()));
    kit::TextDisabled(kit::format("%s", c.summary.c_str()));
    const bool locked = ctx.locked();
    for (const NeedRow& row : c.rows) {
        // The sentence says what is wrong ("It has no zone"), so a row that is done would claim the opposite of the truth.
        if (row.state == needs::NeedState::Met && row.folded.empty()) continue;
        const bool many = row.unmet.size() > 1 || c.n > 1;
        ImGui::PushID(row.rule);
        kit::StatusDot(state_tone(row));
        ImGui::SameLine();
        kit::Chip(ui::shown_text(state_word(row.state)), state_tone(row));
        ImGui::SameLine();
        kit::TextWrapped(kit::format("%s", row.rule->sentence.c_str()));
        if (!row.detail.empty()) kit::TextDisabled(kit::format("%s", row.detail.c_str()));
        for (const FoldedFinding& folded : row.folded) draw_folded(s, folded, locked);
        if (row.one_click) {
            kit::BeginDisabled(locked, "why.object.locked");
            const bool fix = many ? need_button("Fix for all", {}, row.unmet.size(), row.rule->id, kit::Kind::Primary)
                                  : need_button("Fix", {}, 0, row.rule->id, kit::Kind::Primary);
            if (fix) report_fix(s, fix_need_for(s, row.unmet, *row.rule, std::nullopt), *row.rule, row.unmet.size());
            kit::EndDisabled();
            if (locked) kit::DisabledReason("This object is locked; unlock it to fix it.");
        }
        if (row.pick) {
            kit::BeginDisabled(locked, "why.object.locked");
            const bool choose = many ? need_button("Choose for all", {}, row.unmet.size(), row.rule->id, kit::Kind::Secondary)
                                     : need_button("Choose...", {}, 0, row.rule->id, kit::Kind::Secondary);
            if (choose) {
                g_picking = g_picking == row.rule ? nullptr : row.rule;
                g_pick_text[0] = '\0';
            }
            kit::EndDisabled();
            if (g_picking == row.rule && !locked) draw_picker(s, ctx, row);
        }
        if (row.open_panel && need_button("Open", row.rule->fix_arg, 0, row.rule->id, kit::Kind::Secondary)) show_panel(row.rule->fix_arg);
        ImGui::PopID();
    }
}

void draw_needs_section(ui::inspect::ActorContext& ctx) {
    SectionCache& c = g_section;
    Shell* s = g_section_shell;
    if (s == nullptr) return;
    const auto started = std::chrono::steady_clock::now();
    const std::uint64_t allocations = alloc_count_peek();
    if (!c.rows.empty()) {
        draw_rows(*s, ctx, c);
    } else if (!c.kinds_note.empty()) {
        kit::EmptyState(nullptr, "No needs in common", ui::shown_text(c.kinds_note.c_str()));
    } else {
        kit::EmptyState(nullptr, "Nothing to set up", ui::shown_text(needs::editor_registry().census_ready()
                                                           ? "This kind of object has no needs the editor checks."
                                                           : "Counting the game's objects; their needs show here when the count finishes."));
    }
    c.stats.draw_allocations += alloc_count_peek() - allocations;
    const double draw_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
    c.stats.slowest_draw_ms = std::max(c.stats.slowest_draw_ms, draw_ms);
    c.stats.recent_draw_ms[c.stats.draws % c.stats.recent_draw_ms.size()] = static_cast<float>(draw_ms);
    ++c.stats.draws;
}

bool applies_always(const model::Actor&) { return true; }

const ui::inspect::ActorSectionRegistration kNeedsSection{
    {.title = "What this object needs", .applies = applies_always, .draw = draw_needs_section, .order = 1}};

void refresh_badges(Shell& s) {
    const std::vector<IssueRow>& rows = issue_rows(s, ui::PreflightIntent::Export);
    if (g_badges.generation == issue_rows_generation()) return;
    g_badges.generation = issue_rows_generation();
    g_badges.blocking.clear();
    g_badges.left.clear();
    for (const IssueRow& row : rows) {
        if (!row.code.starts_with("OBJ.NEED.") || row.gone || row.severity == Severity::Info) continue;
        for (ActorId id : row.actors) {
            g_badges.left.push_back(id);
            if (row.severity == Severity::Blocking) g_badges.blocking.push_back(id);
        }
    }
    for (std::vector<ActorId>* v : {&g_badges.blocking, &g_badges.left}) {
        std::ranges::sort(*v);
        v->erase(std::unique(v->begin(), v->end()), v->end());
    }
}

}  // namespace

bool has_blocking_need(Shell& s, ActorId id) {
    // Each visible hierarchy row asks; the Problems cache key costs O(issues), so it is checked once per frame.
    if (g_badges.frame != ImGui::GetFrameCount()) {
        g_badges.frame = ImGui::GetFrameCount();
        refresh_badges(s);
    }
    return std::ranges::binary_search(g_badges.blocking, id);
}

std::size_t objects_left_to_set_up(Shell& s) {
    refresh_badges(s);
    return g_badges.left.size();
}

std::optional<ActorId> next_object_to_set_up(Shell& s) {
    refresh_badges(s);
    if (g_badges.left.empty()) return std::nullopt;
    return g_badges.left.front();
}

}  // namespace echo::shell
