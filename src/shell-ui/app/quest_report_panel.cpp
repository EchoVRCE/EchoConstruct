#include <windows.h>
#include <shellapi.h>

#include "quest_report_panel.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <memory>
#include <optional>
#include <string>
#include <unordered_set>
#include <vector>

#include <echo/document-model/document.hpp>
#include <echo/foundation/primitives.hpp>
#include <echo/persistence/quest_overrides.hpp>
#include <echo/quest/quest_preflight.hpp>
#include <echo/quest/rules.hpp>
#include <echo/scripting/build.hpp>
#include <echo/scripting/toolchain_install.hpp>
#include <ui/map_cost.hpp>
#include <ui/names.hpp>
#include <ui/quest_library.hpp>
#include <ui/quest_report_page.hpp>
#include <ui/quest_report_view.hpp>
#include <ui/views.hpp>

#include "commands.hpp"
#include "panels.hpp"
#include "ui_kit.hpp"
#include "kit_imgui.hpp"
#include "ui_mode.hpp"
#include "validation_panel.hpp"

namespace echo::shell {
namespace {

using Kind = model::QuestActorOverride::Kind;

constexpr const char* kPanelId = "QuestReport";

// Rebuilt when another report arrives: the frame loop only filters and draws.
struct ReportRows {
    u64                      generation{~u64{}};
    ui::QuestReportCounts    counts;
    std::string              summary;
    std::vector<u32>         order;   // entries() indexes, display order
    std::vector<std::string> text, hint, search;   // by entries() index
};
ReportRows g_rows;

struct ChecksRows {
    u64                                generation{~u64{}};
    u64                                doc_revision{~u64{}};
    std::vector<ui::PreflightFinding> findings;
};
ChecksRows g_checks;

// The Checks panel's "Before export" list, rebuilt only when the cost meter publishes new lines.
struct BeforeExportRows {
    std::shared_ptr<const ui::MapCost> cost;   // held, so the shown pointers stay valid
    quest::PreflightPanelList          list;
    std::string                        more;
    u64                                report_generation{};
    u64                                report_doc_revision{};   // the document revision when that report was first seen
};
BeforeExportRows g_before;

int         g_severity_filter = 0;   // 0 every entry, 1 warnings only
char        g_search[128]{};
std::string g_note;                  // the last fix's refusal, shown under the toolbar
bool        g_settings_open = false;
std::optional<ui::QuestFixRequest> g_choice;   // the entry a cap or model popup is for
bool        g_open_cap = false, g_open_model = false;

std::string lower(std::string_view text) {
    std::string out(text);
    for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

const ReportRows& report_rows() {
    const ui::QuestReportSnapshot& last = ui::last_quest_report();
    if (g_rows.generation == last.generation) return g_rows;
    g_rows = {};
    g_rows.generation = last.generation;
    if (!last.report) return g_rows;
    const std::span<const quest::ConversionEntry> entries = last.report->entries();
    g_rows.counts = ui::count_quest_report(*last.report);
    g_rows.summary = ui::quest_report_summary(g_rows.counts);
    g_rows.order = ui::quest_report_order(*last.report);
    g_rows.text.resize(entries.size());
    g_rows.hint.resize(entries.size());
    g_rows.search.resize(entries.size());
    for (std::size_t i = 0; i < entries.size(); ++i) {
        g_rows.text[i] = quest::render_entry(entries[i]);
        const std::span<const ui::QuestFix> fixes = ui::quest_fixes_for(entries[i].rule);
        if (!fixes.empty()) g_rows.hint[i] = ui::quest_fix_hint(fixes.front(), entries[i]);
        g_rows.search[i] = lower(g_rows.text[i] + " " + entries[i].reason + " " + entries[i].rule);
    }
    return g_rows;
}

kit::Tone summary_tone(const ui::QuestReportCounts& n) {
    if (n.hard_stops > 0) return kit::Tone::Error;
    if (n.dropped > 0 || n.warnings > 0) return kit::Tone::Warn;
    return kit::Tone::Ok;
}

void note(const Status& status) {
    g_note = status.ok() || status.diagnostics().empty() ? std::string() : status.diagnostics().front().message;
}

void tooltip(const std::string& text) {
    if (!text.empty() && ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip | ImGuiHoveredFlags_AllowWhenDisabled))
        kit::SetTooltip(kit::format("%s", text.c_str()));
}

void select_nodeid(Shell& s, u64 nodeid) {
    const model::Actor* actor = model::find_actor_by_nodeid(s.controller.document(), ActorNameHash{nodeid});
    if (actor == nullptr) return;
    const ActorId id = actor->id;
    s.controller.select(std::span(&id, 1), ui::SelectMode::Replace);
}

void commit_layer(Shell& s, model::QuestOverrides next, const char* label) {
    persist::normalize_quest_overrides(next);
    if (next == s.controller.document().quest_overrides) return;
    note(s.controller.submit_command(persist::author_set_quest_overrides(s.controller.document(), std::move(next), label), label));
}

void commit_actor(Shell& s, ActorNameHash actor, std::vector<model::QuestActorOverride> wanted, const char* label) {
    commit_layer(s, persist::with_actor_overrides(s.controller.document().quest_overrides, actor, std::move(wanted)), label);
}

std::vector<model::QuestActorOverride> actor_overrides(const model::QuestOverrides& layer, ActorNameHash actor) {
    std::vector<model::QuestActorOverride> out;
    for (const model::QuestActorOverride& o : layer.actors)
        if (o.actor == actor) out.push_back(o);
    return out;
}

}  // namespace

void show_in_explorer(const std::filesystem::path& target, bool select) {
    const std::wstring args = select ? L"/select,\"" + target.wstring() + L"\"" : L"\"" + target.wstring() + L"\"";
    ShellExecuteW(nullptr, L"open", L"explorer.exe", args.c_str(), nullptr, SW_SHOWNORMAL);
}

namespace {

// A fix button: a layer fix applies now; a cap or a model asks first; the script compiler opens the settings below.
void fix_button(Shell& s, const ui::QuestFix& fix, const quest::ConversionEntry& e, const std::string& hint) {
    if (kit::Button(ui::shown_text(fix.label.data()), kit::Kind::Secondary, kit::Size::Sm)) {
        if (fix.kind == ui::PreflightFix::QuestTextureCap) {
            g_choice = ui::QuestFixRequest{fix.kind, e};
            g_open_cap = true;
        } else if (fix.kind == ui::PreflightFix::QuestReplaceModel) {
            g_choice = ui::QuestFixRequest{fix.kind, e};
            g_open_model = true;
        } else if (fix.kind == ui::PreflightFix::OpenScriptCompilerSettings) {
            g_settings_open = true;
            script::forget_android_tools_state();
        } else {
            note(ui::apply_quest_fix(s.controller, e, fix));
        }
    }
    tooltip(hint);
}

void draw_entry(Shell& s, const quest::ConversionEntry& e, u32 index) {
    const ReportRows& rows = g_rows;
    ImGui::PushID(static_cast<int>(index));
    kit::StatusDot(e.severity == Severity::Warning ? kit::Tone::Warn : kit::Tone::Info);
    ImGui::SameLine();
    kit::TextWrapped(kit::format("%s", rows.text[index].c_str()));
    if (const std::string_view family = ui::quest_family_title(e.family); !family.empty()) {
        kit::TextDisabled(kit::format("%.*s  %s", static_cast<int>(family.size()), family.data(), e.rule.c_str()));
    }
    if (!rows.hint[index].empty()) kit::TextWrapped(kit::format("Suggested: %s", rows.hint[index].c_str()));
    if (!e.go_to.empty()) kit::TextDisabled(kit::format("Change it by hand in: %s", e.go_to.c_str()));
    const bool has_object = e.actor != 0 && model::find_actor_by_nodeid(s.controller.document(), ActorNameHash{e.actor}) != nullptr;
    if (has_object) {
        if (kit::Button("Show me", kit::Kind::Secondary, kit::Size::Sm)) select_nodeid(s, e.actor);
        tooltip("Selects the object in the map and in Scene.");
    }
    for (const ui::QuestFix& fix : ui::quest_fixes_for(e.rule)) {
        if (fix.kind == ui::PreflightFix::None) continue;
        if (has_object || &fix != &ui::quest_fixes_for(e.rule).front()) ImGui::SameLine();
        fix_button(s, fix, e, ui::quest_fix_hint(fix, e));
    }
    ImGui::Separator();
    ImGui::PopID();
}

// Models already used in the level: the picker Replace model on Quest offers.
void draw_model_popup(Shell& s) {
    if (!ImGui::BeginPopup("quest_pick_model")) return;
    kit::TextUnformatted("Draw this model on Quest instead:");
    std::unordered_set<u64> seen;
    for (const model::Actor& a : s.controller.document().actors) {
        const u64 asset = ui::actor_model_asset(a);
        if (asset == 0 || !seen.insert(asset).second) continue;
        const std::string name = ui::display_symbol(s.session().names(), asset);
        ImGui::PushID(static_cast<int>(seen.size()));
        if (kit::Selectable(kit::label(name.c_str())) && g_choice) {
            if (const ui::QuestFix* fix = ui::find_quest_fix(g_choice->entry.rule, "replace_model"))
                note(ui::apply_quest_fix(s.controller, g_choice->entry, *fix, {.asset = asset}));
            else {
                const ActorNameHash actor{g_choice->entry.actor};
                std::vector<model::QuestActorOverride> wanted = actor_overrides(s.controller.document().quest_overrides, actor);
                std::erase_if(wanted, [](const model::QuestActorOverride& o) { return o.kind == Kind::Hide || o.kind == Kind::ReplaceAsset; });
                wanted.push_back({actor, Kind::ReplaceAsset, asset, 0});
                commit_actor(s, actor, std::move(wanted), "Replace model on Quest");
            }
            g_choice.reset();
            ImGui::CloseCurrentPopup();
        }
        ImGui::PopID();
    }
    ImGui::EndPopup();
}

void draw_cap_popup(Shell& s) {
    if (!ImGui::BeginPopup("quest_pick_cap")) return;
    kit::TextUnformatted("Largest texture size on Quest:");
    for (const u32 cap : ui::kQuestTextureCaps) {
        const std::string label = std::to_string(cap) + " px";
        if (kit::Selectable(kit::gated_label(label.c_str())) && g_choice) {
            if (const ui::QuestFix* fix = ui::find_quest_fix(g_choice->entry.rule, "texture_cap"))
                note(ui::apply_quest_fix(s.controller, g_choice->entry, *fix, {.texture_cap = cap}));
            g_choice.reset();
            ImGui::CloseCurrentPopup();
        }
    }
    ImGui::EndPopup();
}

void open_requested_popups() {
    if (std::optional<ui::QuestFixRequest> request = ui::take_quest_fix_request()) {
        if (request->kind == ui::PreflightFix::QuestTextureCap) g_open_cap = true;
        else if (request->kind == ui::PreflightFix::QuestReplaceModel) g_open_model = true;
        else if (request->kind == ui::PreflightFix::OpenScriptCompilerSettings) g_settings_open = true;
        g_choice = std::move(*request);
    }
    if (g_open_cap) ImGui::OpenPopup("quest_pick_cap");
    if (g_open_model) ImGui::OpenPopup("quest_pick_model");
    g_open_cap = g_open_model = false;
}

void draw_settings(Shell& s) {
    ui::EditorSession& session = s.session();
    ImGui::SetNextItemOpen(true, g_settings_open ? ImGuiCond_Always : ImGuiCond_Once);
    g_settings_open = false;
    if (!kit::CollapsingHeader("Quest export settings")) return;

    persist::ExportTargets targets = session.export_targets();
    bool pc = targets.pc, quest = targets.quest;
    if (kit::Checkbox(kit::label("PC level"), &pc) && (pc || quest)) session.set_export_targets({pc, quest});
    ImGui::SameLine();
    if (kit::Checkbox(kit::label("Quest level"), &quest) && (pc || quest)) session.set_export_targets({pc, quest});
    kit::SetItemTooltip("Export writes every checked level. At least one stays checked.");

    persist::QuestExportSettings quest_settings = session.quest_export();
    // The Install on headset window picks the level. This only shows and clears a choice an older project or an agent saved.
    if (quest_settings.headset_level) {
        std::string_view level = *quest_settings.headset_level;
        if (level.ends_with("_lowspec")) level.remove_suffix(std::string_view("_lowspec").size());
        kit::TextWrapped(kit::format("On the headset this map replaces %s.", level_display_name(level).c_str()));
        ImGui::SameLine();
        if (kit::Button("Use its own name", kit::Kind::Secondary, kit::Size::Sm)) {
            quest_settings.headset_level.reset();
            session.set_quest_export(std::move(quest_settings));
        }
    }

    const persist::QuestRuntime runtime = session.quest_export().runtime;
    ImGui::SetNextItemWidth(px(140));
    if (ImGui::BeginCombo("Quest runtime", runtime == persist::QuestRuntime::Nevr ? "With Echo Combat" : "Stock")) {
        for (const auto& [choice, label] : {std::pair{persist::QuestRuntime::Stock, "Stock"}, std::pair{persist::QuestRuntime::Nevr, "With Echo Combat"}}) {
            if (!ImGui::Selectable(label, runtime == choice) || runtime == choice) continue;
            persist::QuestExportSettings next = session.quest_export();
            next.runtime = choice;
            session.set_quest_export(std::move(next));
        }
        ImGui::EndCombo();
    }
    ImGui::SetItemTooltip("The Quest game the headset pack is made for. Stock: the stock Quest game, which has no combat in custom levels. "
                          "With Echo Combat: a community runtime that adds it; combat parts carry, unverified, until a headset run proves them.");

    const model::QuestOverrides& layer = s.controller.document().quest_overrides;
    const std::string cap_text = layer.texture_max_dim ? std::to_string(*layer.texture_max_dim) + " px" : std::string("None");
    ImGui::SetNextItemWidth(px(140));
    if (kit::BeginCombo(kit::label("Quest texture cap"), kit::opt_text(cap_text.c_str()))) {
        if (kit::Selectable(kit::label("None"), !layer.texture_max_dim)) {
            model::QuestOverrides next = layer;
            next.texture_max_dim.reset();
            commit_layer(s, std::move(next), "Set Quest texture cap");
        }
        for (const u32 cap : ui::kQuestTextureCaps) {
            const std::string label = std::to_string(cap) + " px";
            if (kit::Selectable(kit::gated_label(label.c_str()), layer.texture_max_dim == cap)) {
                model::QuestOverrides next = layer;
                next.texture_max_dim = cap;
                commit_layer(s, std::move(next), "Set Quest texture cap");
            }
        }
        ImGui::EndCombo();
    }
    bool full_size = layer.keep_full_size;
    if (kit::Checkbox(kit::label("Keep full size textures"), &full_size)) {
        model::QuestOverrides next = layer;
        next.keep_full_size = full_size;
        commit_layer(s, std::move(next), full_size ? "Keep full size textures on Quest" : "Fit textures to the headset");
    }
    kit::SetItemTooltip("Off: a level too heavy for the headset gets its surface textures compressed more, then made smaller, until it fits; "
                          "the report lists each one. On: nothing is reduced, and the level may not load.");

    const std::span<const model::QuestWorld> worlds = ui::quest_world_choices();
    if (worlds.size() > 1 && kit::BeginSegmented("##quest_world")) {
        if (kit::SegmentButton("Project world", layer.world == model::QuestWorld::Project)) {
            model::QuestOverrides next = layer;
            next.world = model::QuestWorld::Project;
            commit_layer(s, std::move(next), "Use the project world on Quest");
        }
        if (kit::SegmentButton("Lowspec world", layer.world == model::QuestWorld::Lowspec)) {
            model::QuestOverrides next = layer;
            next.world = model::QuestWorld::Lowspec;
            commit_layer(s, std::move(next), "Use the lowspec world on Quest");
        }
        kit::EndSegmented();
    }

    const std::filesystem::path& opened = s.controller.quest_library().packages();
    const std::filesystem::path& packages = opened.empty() ? s.settings.quest_packages : opened;
    kit::TextWrapped(kit::format("Quest files: %s", packages.empty() ? "not set. Choose the folder in Settings > Game." : echo::path_utf8(packages).c_str()));
}

void draw_report_body(Shell& s) {
    open_requested_popups();
    draw_cap_popup(s);
    draw_model_popup(s);
    if (!s.session().is_open()) {
        kit::EmptyState(ICON_LC_HEADSET, "No level is open", nullptr);
        return;
    }
    const ui::QuestReportSnapshot& last = ui::last_quest_report();
    const ReportRows&              rows = report_rows();
    if (!last.report) {
        kit::EmptyState(ICON_LC_HEADSET, "No Quest export yet",
                        "Export with the Quest level checked: every conversion, stand-in and drop is listed here, with a fix.");
        draw_settings(s);
        return;
    }
    kit::TextDisabled(kit::format("%s %s, as of %s", last.kind == ui::QuestReportKind::Prediction ? "Prediction for" : "Quest export of",
                        last.level.c_str(), last.as_of.c_str()));
    kit::ChipF(summary_tone(rows.counts), "%s", rows.summary.c_str());
    if (!last.folder.empty()) {
        ImGui::SameLine();
        if (kit::Button("Show in folder", kit::Kind::Tertiary, kit::Size::Sm)) show_in_explorer(last.folder, true);
        ImGui::SameLine();
        if (kit::Button("Open the report file", kit::Kind::Tertiary, kit::Size::Sm)) show_in_explorer(last.folder.parent_path() / ui::kQuestReportFile, true);
    }
    for (const Diagnostic& stop : last.report->hard_stops()) {
        kit::BeginBanner(kit::Tone::Error, ui::shown_text(stop.message.c_str()));
        kit::EndBanner();
    }
    if (!g_note.empty()) {
        kit::BeginBanner(kit::Tone::Warn, ui::shown_text(g_note.c_str()));
        if (kit::Button("Dismiss", kit::Kind::Tertiary, kit::Size::Sm)) g_note.clear();
        kit::EndBanner();
    }
    draw_settings(s);

    if (kit::BeginSegmented("##quest_filter")) {
        if (kit::SegmentButton("Everything", g_severity_filter == 0)) g_severity_filter = 0;
        if (kit::SegmentButton("Warnings only", g_severity_filter == 1)) g_severity_filter = 1;
        kit::EndSegmented();
    }
    ImGui::SameLine();
    kit::SearchField("##quest_search", g_search, sizeof g_search, "Search the report");
    const std::string needle = lower(g_search);

    const std::span<const quest::ConversionEntry> entries = last.report->entries();
    std::size_t at = 0;
    for (std::size_t g = 0; g < ui::kQuestReportGroups; ++g) {
        const auto group = static_cast<ui::QuestReportGroup>(g);
        std::size_t end = at;
        while (end < rows.order.size() && ui::quest_report_group(entries[rows.order[end]]) == group) ++end;
        if (end == at) continue;
        const std::string title = std::string(ui::quest_report_group_title(group)) + " (" + std::to_string(end - at) + ")###group" + std::to_string(g);
        if (kit::CollapsingHeader(ui::shown_text(title.c_str()), group == ui::QuestReportGroup::Dropped || group == ui::QuestReportGroup::Converted
                                                       ? ImGuiTreeNodeFlags_DefaultOpen : 0)) {
            const std::string_view group_note = ui::quest_report_group_note(group);
            kit::TextDisabled(kit::format("%.*s", static_cast<int>(group_note.size()), group_note.data()));
            for (std::size_t i = at; i < end; ++i) {
                const u32 index = rows.order[i];
                if (g_severity_filter == 1 && entries[index].severity != Severity::Warning) continue;
                if (!needle.empty() && rows.search[index].find(needle) == std::string::npos) continue;
                draw_entry(s, entries[index], index);
            }
        }
        at = end;
    }
}

const PanelRegistration kQuestReportPanel{{
    .id = kPanelId,
    .title = "Quest report",
    .icon = ICON_LC_HEADSET,
    .slot = DockSlot::Right,
    .order = 5,
    .body = draw_report_body,
    .starts_closed = true,
    .modes = mode_bit(UiMode::Publish),
}};

struct ActorOutcome {
    u64         generation{~u64{}};
    u64         nodeid{};
    std::string chip;    // "Quest: dropped"; empty when the report says nothing about it
    kit::Tone   tone{kit::Tone::Neutral};
    std::vector<std::string> lines;
};
ActorOutcome g_actor;

const ActorOutcome& actor_outcome(u64 nodeid) {
    const ui::QuestReportSnapshot& last = ui::last_quest_report();
    if (g_actor.generation == last.generation && g_actor.nodeid == nodeid) return g_actor;
    g_actor = {last.generation, nodeid};
    if (!last.report) return g_actor;
    std::optional<ui::QuestReportGroup> worst;
    for (const quest::ConversionEntry& e : last.report->entries()) {
        if (e.actor != nodeid) continue;
        const ui::QuestReportGroup g = ui::quest_report_group(e);
        if (!worst || g < *worst) worst = g;
        g_actor.lines.push_back(quest::render_entry(e));
    }
    if (!worst) return g_actor;
    switch (*worst) {
        case ui::QuestReportGroup::Dropped: g_actor.chip = "Quest: dropped", g_actor.tone = kit::Tone::Warn; break;
        case ui::QuestReportGroup::Converted: g_actor.chip = "Quest: converted", g_actor.tone = kit::Tone::Info; break;
        case ui::QuestReportGroup::Unverified: g_actor.chip = "Quest: unverified", g_actor.tone = kit::Tone::Neutral; break;
        case ui::QuestReportGroup::Override: g_actor.chip = "Quest: your override", g_actor.tone = kit::Tone::Accent; break;
    }
    return g_actor;
}

}  // namespace

void open_quest_report() { show_panel(kPanelId); }

void draw_quest_report(Shell& s) { draw_report_body(s); }

void draw_quest_report_summary(Shell&) {
    const ui::QuestReportSnapshot& last = ui::last_quest_report();
    if (!last.report) return;
    const ReportRows& rows = report_rows();
    ImGui::PushID("quest_summary");
    kit::ChipF(summary_tone(rows.counts), "Quest: %s", rows.summary.c_str());
    ImGui::SameLine();
    if (kit::Button("View report", kit::Kind::Tertiary, kit::Size::Sm)) open_quest_report();
    for (const Diagnostic& stop : last.report->hard_stops()) {
        kit::BeginBanner(kit::Tone::Error, ui::shown_text(stop.message.c_str()));
        kit::EndBanner();
    }
    ImGui::PopID();
}

// What a Quest export of the open map would carry, drop or stop on, from the cost meter's cached lines (no work per
// frame beyond drawing them).
void draw_before_export(Shell& s) {
    const std::shared_ptr<const ui::MapCost> cost = ui::map_cost_meter().snapshot();
    if (cost != g_before.cost) {
        g_before.cost = cost;
        g_before.list = cost != nullptr ? quest::preflight_panel_lines(cost->quest_preflight) : quest::PreflightPanelList{};
        g_before.more = g_before.list.more != 0 ? quest::preflight_more_text(g_before.list.more) : std::string();
    }
    if (g_before.list.shown.empty()) return;
    kit::SubHeading("Before export");
    ImGui::PushID("before_export");
    for (std::size_t i = 0; i < g_before.list.shown.size(); ++i) {
        const quest::QuestPreflightLine& l = *g_before.list.shown[i];
        ImGui::PushID(static_cast<int>(i));
        kit::StatusDot(l.severity == Severity::Blocking ? kit::Tone::Error : l.severity == Severity::Warning ? kit::Tone::Warn : kit::Tone::Info);
        ImGui::SameLine();
        ImGui::TextWrapped("%s", l.message.c_str());
        if (!l.hint.empty()) ImGui::TextDisabled("%s", l.hint.c_str());
        if (!l.nodeids.empty() && kit::Button("Show me", kit::Kind::Secondary, kit::Size::Sm)) {
            std::vector<ActorId> actors;
            for (const u64 nodeid : l.nodeids)
                if (const model::Actor* actor = model::find_actor_by_nodeid(s.controller.document(), ActorNameHash{nodeid})) actors.push_back(actor->id);
            if (!actors.empty()) s.controller.select(actors, ui::SelectMode::Replace);
        }
        ImGui::PopID();
    }
    if (!g_before.more.empty()) ImGui::TextDisabled("%s", g_before.more.c_str());
    ImGui::PopID();
}

void draw_quest_platforms_group(Shell& s) {
    const ui::QuestReportSnapshot& last = ui::last_quest_report();
    if (!kit::CollapsingHeader("Platforms: Quest###checks_quest", ImGuiTreeNodeFlags_DefaultOpen)) return;
    if (g_before.report_generation != last.generation) {
        g_before.report_generation = last.generation;
        g_before.report_doc_revision = s.doc_revision;
    }
    if (!last.report || s.doc_revision != g_before.report_doc_revision) draw_before_export(s);
    if (!last.report) {
        kit::TextDisabled("No Quest export yet. Export with the Quest level checked to see what changes on the headset.");
        return;
    }
    if (g_checks.generation != last.generation || g_checks.doc_revision != s.doc_revision) {
        g_checks.generation = last.generation;
        g_checks.doc_revision = s.doc_revision;
        g_checks.findings = ui::quest_report_findings(*last.report, s.controller.document());
    }
    const ReportRows& rows = report_rows();
    kit::ChipF(summary_tone(rows.counts), "%s", rows.summary.c_str());
    ImGui::SameLine();
    kit::TextDisabled(kit::format("as of %s", last.as_of.c_str()));
    ImGui::SameLine();
    if (kit::Button("Open the Quest report", kit::Kind::Tertiary, kit::Size::Sm)) open_quest_report();
    constexpr std::size_t kShown = 8;
    for (std::size_t i = 0; i < g_checks.findings.size() && i < kShown; ++i) {
        const ui::PreflightFinding& f = g_checks.findings[i];
        ImGui::PushID(static_cast<int>(i));
        kit::StatusDot(f.severity == Severity::Blocking ? kit::Tone::Error : kit::Tone::Warn);
        ImGui::SameLine();
        kit::TextWrapped(kit::format("%s", f.message.c_str()));
        if (!f.hint.empty()) kit::TextDisabled(kit::format("%s", f.hint.c_str()));
        if (!f.actors.empty()) {
            if (kit::Button("Show me", kit::Kind::Secondary, kit::Size::Sm)) s.controller.select(f.actors, ui::SelectMode::Replace);
            ImGui::SameLine();
        }
        const auto apply = [&](ui::PreflightFix kind, const std::string& label) {
            if (kind == ui::PreflightFix::None || !kit::Button(ui::shown_text(label.c_str()), kit::Kind::Secondary, kit::Size::Sm)) return;
            ui::PreflightFinding chosen = f;
            chosen.fix = kind;
            note(apply_preflight_fix(s, chosen));
            if (ui::quest_fix_needs_choice(kind) || !ui::quest_fix_edits_layer(kind)) open_quest_report();
        };
        apply(f.fix, f.fix_label);
        if (f.alt_fix != ui::PreflightFix::None) ImGui::SameLine();
        apply(f.alt_fix, f.alt_fix_label);
        ImGui::PopID();
    }
    if (g_checks.findings.size() > kShown) kit::TextDisabled(kit::format("%zu more in the Quest report.", g_checks.findings.size() - kShown));
}

void draw_inspector_quest_section(Shell& s, const model::Actor& actor, bool locked) {
    const ActorOutcome& outcome = actor_outcome(static_cast<u64>(actor.nodeid));
    if (!outcome.chip.empty()) {
        kit::Chip(ui::shown_text(outcome.chip.c_str()), outcome.tone);
        for (const std::string& line : outcome.lines) kit::TextWrapped(kit::format("%s", line.c_str()));
    } else {
        kit::TextDisabled(kit::format(ui::last_quest_report().report ? "The last Quest export kept this object as on PC."
                                                           : "Export to Quest to see what happens to this object on the headset."));
    }
    const model::QuestOverrides&           layer = s.controller.document().quest_overrides;
    std::vector<model::QuestActorOverride> mine = actor_overrides(layer, actor.nodeid);
    const auto has = [&](Kind kind) { return std::ranges::find(mine, kind, &model::QuestActorOverride::kind) != mine.end(); };
    const auto without = [&](Kind kind) {
        std::vector<model::QuestActorOverride> out = mine;
        std::erase_if(out, [kind](const model::QuestActorOverride& o) { return o.kind == kind; });
        return out;
    };
    kit::BeginDisabled(locked, "why.object.locked");
    const bool hidden = has(Kind::Hide);
    if (kit::BeginSegmented("##quest_hide")) {
        if (kit::SegmentButton("Shown on Quest", !hidden) && hidden) commit_actor(s, actor.nodeid, without(Kind::Hide), "Show on Quest");
        if (kit::SegmentButton("Hidden on Quest", hidden) && !hidden)
            commit_actor(s, actor.nodeid, {{actor.nodeid, Kind::Hide, 0, 0}}, "Hide on Quest");
        kit::EndSegmented();
    }
    tooltip("Hidden objects are left out of the Quest level only; the PC level keeps them. The report lists each one.");
    if (!hidden) {
        std::int8_t bias = 0;
        u64         replaced = 0;
        for (const model::QuestActorOverride& o : mine) {
            if (o.kind == Kind::LodBias) bias = o.lod_bias;
            if (o.kind == Kind::ReplaceAsset) replaced = o.asset;
        }
        const auto set_bias = [&](std::int8_t to, const char* label) {
            std::vector<model::QuestActorOverride> next = without(Kind::LodBias);
            if (to != 0) next.push_back({actor.nodeid, Kind::LodBias, 0, to});
            commit_actor(s, actor.nodeid, std::move(next), label);
        };
        if (kit::BeginSegmented("##quest_lod")) {
            if (kit::SegmentButton("Full detail", bias == 0) && bias != 0) set_bias(0, "Full detail on Quest");
            if (kit::SegmentButton("Simpler", bias == -1) && bias != -1) set_bias(-1, "Simpler mesh on Quest");
            if (kit::SegmentButton("Simplest", bias == -2) && bias != -2) set_bias(-2, "Simplest mesh on Quest");
            kit::EndSegmented();
        }
        tooltip("How much the Quest export simplifies this object's mesh (LOD bias 0, -1, -2).");
        bool separate = has(Kind::KeepSeparate);
        if (kit::Checkbox(kit::label("Keep separate on Quest"), &separate)) {
            const ActorNameHash objects[] = {actor.nodeid};
            note(ui::set_keep_separate(s.controller, objects, separate));
        }
        tooltip("The Quest export combines objects that never move or change into fewer meshes, so the map runs faster. Tick this to leave this object out of that.");
        if (replaced != 0) kit::Text(kit::format("Quest draws: %s", ui::display_symbol(s.session().names(), replaced).c_str()));
        if (kit::Button("Replace model on Quest...", kit::Kind::Secondary, kit::Size::Sm, nullptr, ui::shown_text(ui::why_no_quest_model(actor)))) {
            quest::ConversionEntry target;
            target.actor = static_cast<u64>(actor.nodeid);
            target.subject = actor.name;
            g_choice = ui::QuestFixRequest{ui::PreflightFix::QuestReplaceModel, std::move(target)};
            ImGui::OpenPopup("quest_pick_model");
        }
        if (replaced != 0) {
            ImGui::SameLine();
            if (kit::Button("Use its own model", kit::Kind::Tertiary, kit::Size::Sm))
                commit_actor(s, actor.nodeid, without(Kind::ReplaceAsset), "Use its own model on Quest");
        }
        draw_model_popup(s);
    }
    kit::EndDisabled();
    if (!g_note.empty()) kit::TextWrapped(kit::format("%s", g_note.c_str()));
}

}  // namespace echo::shell
