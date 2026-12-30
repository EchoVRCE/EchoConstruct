// The Check map window: every problem, how big the map is, what Quest changes, and what changed since the last Play.
#include <algorithm>
#include <array>
#include <chrono>
#include <iterator>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include <imgui.h>

#include "cost_meter.hpp"
#include "kit_imgui.hpp"
#include "lucide_icons.h"
#include "panels.hpp"
#include "play_changes.hpp"
#include "play_panel.hpp"
#include "quest_report_panel.hpp"
#include "ready_lines.hpp"
#include "source_watch_ui.hpp"
#include "theme.hpp"
#include "ui_kit.hpp"
#include "validation_panel.hpp"
#include "viewport_tools.hpp"
#include <ui/finding_text.hpp>
#include <ui/map_cost.hpp>
#include <ui/shell_layout.hpp>

namespace echo::shell {
namespace {

void heading(const char* text) {
    ImGui::Spacing();
    kit::PushFont(kit::Font::Title);
    kit::TextUnformatted(kit::text(text));
    kit::PopFont();
}

void note(const std::string& text) {
    ImGui::PushStyleColor(ImGuiCol_Text, tok::text_2);
    kit::TextWrapped(kit::format("%s", text.c_str()));
    ImGui::PopStyleColor();
}

// A window beside the map stays open while the problems are repaired.
void leave_dialog(Shell& s) {
    if (dialog_is_open()) close_window(s);
}

std::string grouped(u64 value) {
    std::string text = std::to_string(value);
    for (std::size_t at = text.size(); at > 3; at -= 3) text.insert(at - 3, ",");
    return text;
}

std::string megabytes(u64 bytes) { return grouped((bytes + (1u << 19)) >> 20) + " MB"; }

std::string used_text(const ui::CostColumn& column) { return std::to_string(column.percent()) + "% used"; }

// "PC: doesn't fit. Use fewer or smaller pictures."
void fit_line(const char* name, const ui::CostColumn& column) {
    if (!column.measured) return note(std::string(name) + ": not measured yet. " + column.missing);
    const bool fits = column.percent() <= 100;
    const auto share = [](u64 here, u64 limit) { return limit == 0 ? 0.0 : static_cast<double>(here) / static_cast<double>(limit); };
    const bool pictures = column.ref_memory_bytes != 0 || share(column.texture_bytes, column.ref_texture_bytes) >= share(column.triangles, column.ref_triangles);
    kit::StatusDot(fits ? kit::Tone::Ok : kit::Tone::Warn);
    ImGui::SameLine();
    kit::TextWrapped(kit::format("%s: %s", name, fits ? "fits." : pictures ? "doesn't fit. Use fewer or smaller pictures." : "doesn't fit. Use fewer or simpler models."));
}

void quest_fit_line(const ui::CostColumn& quest) {
    if (!quest.measured) return fit_line("Quest", quest);
    const ui::QuestFit fit = quest_fit_now();
    if (fit.verdict == ui::QuestFit::Verdict::Measuring) return note("Quest: measuring the busiest spot...");
    kit::StatusDot(fit.verdict == ui::QuestFit::Verdict::TooHeavy ? kit::Tone::Warn : kit::Tone::Ok);
    ImGui::SameLine();
    kit::TextWrapped(kit::format("Quest: %s", fit.text.c_str()));
}

void number_row(const char* label, const std::string& here, const std::string& limit, bool over = false) {
    ImGui::TableNextRow();
    ImGui::TableNextColumn();
    kit::TextUnformatted(kit::text(label));
    ImGui::TableNextColumn();
    ImGui::PushStyleColor(ImGuiCol_Text, over ? tok::warn : tok::text);
    kit::TextUnformatted(ui::shown_text(here));
    ImGui::PopStyleColor();
    ImGui::TableNextColumn();
    kit::TextUnformatted(ui::shown_text(limit));
}

// `spot`: a Quest map's triangles in its busiest spot, nullopt while they are measured. Null for PC.
void draw_column(const char* id, const char* name, const ui::CostColumn& column, u64 draws, const std::optional<u64>* spot) {
    const u32         quest_percent = quest_fit_now().percent;
    const std::string used = spot == nullptr ? used_text(column) : *spot ? std::to_string(quest_percent) + "% used" : std::string();
    if (!column.measured || !begin_section(id, ui::shown_text(name), ui::shown_text(used), true)) return;
    if (ImGui::BeginTable("##numbers", 3, ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_BordersInnerH)) {
        kit::TableSetupColumn(kit::label("##what"));
        kit::TableSetupColumn(kit::label("This map"));
        kit::TableSetupColumn(kit::label("Limit"));
        ImGui::TableHeadersRow();
        if (spot != nullptr) {
            number_row("Busiest spot now, triangles that stand still", *spot ? grouped(**spot) : "Measuring...", grouped(ui::kQuestSpotMost), spot->value_or(0) > ui::kQuestSpotMost);
            number_row("Busiest spot after the export simplifies it", !*spot ? "Measuring..." : **spot <= ui::kQuestSpotTriangles ? grouped(**spot) : "About " + grouped(std::max(ui::kQuestSpotTriangles, **spot / ui::kQuestExportLeaves)), grouped(ui::kQuestSpotTriangles), spot->value_or(0) > ui::kQuestSpotMost);
        }
        if (column.ref_memory_bytes != 0) {
            number_row("Triangles of all models, each counted once", grouped(column.triangles), "No fixed limit");
            number_row("Memory, after the export makes it fit", megabytes(column.memory_bytes), megabytes(column.ref_memory_bytes), column.memory_bytes > column.ref_memory_bytes);
        } else {
            number_row("Triangles of all models, each counted once", grouped(column.triangles), grouped(column.ref_triangles), column.triangles > column.ref_triangles);
            number_row("Pictures", megabytes(column.texture_bytes), megabytes(column.ref_texture_bytes), column.texture_bytes > column.ref_texture_bytes);
        }
        number_row("Draw calls", grouped(draws), "No fixed limit");
        ImGui::EndTable();
    }
    end_section();
}

void draw_heaviest(Shell& s, const ui::MapCost& cost) {
    if (cost.top.empty() || !begin_section("check.heaviest", "The heaviest objects", nullptr, true)) return;
    for (const ui::CostContributor& object : cost.top) {
        ImGui::PushID(&object);
        ImGui::AlignTextToFramePadding();
        const std::vector<model::Actor>& actors = s.controller.document().actors;
        const model::Actor* placed = model::find_actor_by_nodeid(s.controller.document(), ActorNameHash{object.nodeid});
        const bool          listed = placed != nullptr && s.outline.size() == actors.size();   // the Scene list has a name for each
        kit::TextUnformatted(ui::shown_text((listed ? s.outline[static_cast<u32>(placed - actors.data())].label : object.name) + ": " + grouped(object.triangles) + " triangles, " + grouped(object.draws)
                                            + (object.draws == 1 ? " draw call" : " draw calls")));
        ImGui::SameLine();
        if (kit::Button("Select", kit::Kind::Tertiary, kit::Size::Sm)) {
            if (const model::Actor* actor = model::find_actor_by_nodeid(s.controller.document(), ActorNameHash{object.nodeid})) {
                const ActorId id = actor->id;
                s.controller.select(std::span(&id, 1), ui::SelectMode::Replace);
                frame_selection(s);
                leave_dialog(s);
            }
        }
        ImGui::PopID();
    }
    end_section();
}

void draw_size(Shell& s, Targets targets, const ui::MapCost* cost) {
    heading("Size");
    if (cost == nullptr) return note(ui::map_cost_meter().busy() ? "Measuring the map..." : "Not measured yet.");
    if (targets.pc) fit_line("PC", cost->pc);
    if (targets.quest && quest_files_set(s)) quest_fit_line(cost->quest);
}

void draw_numbers(Shell& s, bool quest, const ui::MapCost* cost) {
    if (cost == nullptr) return;
    draw_column("check.pc", "Size on PC", cost->pc, cost->draw_calls, nullptr);
    if (quest && quest_files_set(s)) {
        const std::optional<u64> spot = busiest_quest_spot();
        draw_column("check.quest", "Size on Quest", cost->quest, cost->quest_load.draws, &spot);
    }
    draw_heaviest(s, *cost);
    std::string how = "Measured at " + cost->measured_at + " from the map as it is now. The limit is the heaviest level the game ships; for the busiest spot it is what the Quest export works towards.";
    if (quest) how += " Frame rate can't be known here: try the map on the headset.";
    note(how);
    if (cost->undecoded > 0) note(std::to_string(cost->undecoded) + (cost->undecoded == 1 ? " file" : " files") + " couldn't be read and count as nothing.");
}

// Each sentence once, with a button to its objects when it has any.
void draw_notes(Shell& s, std::span<const IssueRow> rows) {
    std::vector<std::string_view> said;
    for (std::size_t i = 0; i < rows.size(); ++i) {
        const IssueRow& row = rows[i];
        if (std::ranges::find(said, row.message) != said.end()) continue;
        said.push_back(row.message);
        ImGui::PushID(static_cast<int>(i));
        if (!row.actors.empty()) {
            if (kit::Button("Show me", kit::Kind::Tertiary, kit::Size::Sm)) {
                open_issue_row(s, row);
                leave_dialog(s);
            }
            ImGui::SameLine();
        }
        kit::TextWrapped(kit::format("%s", row.message.c_str()));
        ImGui::PopID();
    }
}

// What Quest does differently: no problems, so nothing counts them.
void draw_quest_notes(Shell& s, const ui::MapCost* cost) {
    std::vector<IssueRow> notes;
    for (const ui::PreflightFinding& f : quest_findings(cost, s.controller.document()))
        if (f.severity == Severity::Info || ui::finding_text(f.code).note) notes.push_back({.severity = f.severity, .code = f.code, .message = f.message, .actors = f.actors});
    if (notes.empty()) return;
    heading("Good to know");
    draw_notes(s, notes);
}

bool game_ready() { return !game_folder().empty() && std::ranges::all_of(install_checks(), &ui::PartCheck::ok); }

void draw_game_setup(Shell& s) {
    if (game_ready()) return;
    heading("Playing on this PC");
    if (game_folder().empty()) note("Echo VR was not found on this PC, so Play can't start it.");
    for (const ui::PartCheck& part : install_checks())
        if (!part.ok) note(part.problem);
    if (kit::Button("Set up the game", kit::Kind::Secondary, kit::Size::Sm)) open_window(s, "settings", "game");
}

void check_again(Shell& s) {
    (void)preflight_findings(s, problems_intent(), export_map_name_view(s), true);
    refresh_install_checks();
    ui::map_cost_meter().refresh();
}

void fix_safe(Shell& s) {
    const std::size_t applied = apply_safe_fixes(s, preflight_findings(s, problems_intent(), export_map_name_view(s), true));
    message(s, applied == 0 ? std::string("Nothing here can be fixed by itself.") : std::to_string(applied) + (applied == 1 ? " thing was fixed." : " things were fixed."));
}

void draw_problems_page(Shell& s) {
    static IssueList list;
    list.intent = problems_intent();
    prepare_issue_list(s, list);

    const bool play = problems_intent() == ui::PreflightIntent::Play;
    kit::BeginSegmented("##check_for");
    if (kit::SegmentButton("For Export", !play)) set_problems_intent(ui::PreflightIntent::Export);
    if (kit::SegmentButton("For Play", play)) set_problems_intent(ui::PreflightIntent::Play);
    kit::EndSegmented();
    kit::SameLineIfFits(kit::ButtonWidth("Check again", kit::Kind::Secondary, kit::Size::Sm));
    if (kit::Button("Check again", kit::Kind::Secondary, kit::Size::Sm, "issues.check_again")) check_again(s);
    kit::SameLineIfFits(kit::ButtonWidth("Fix what is safe to fix", kit::Kind::Secondary, kit::Size::Sm));
    const char* no_fix = list.safe_fixes == 0 ? ui_text("checks.no_safe_fix") : nullptr;
    if (kit::Button("Fix what is safe to fix", kit::Kind::Secondary, kit::Size::Sm, "ux5.fix_safe", ui::shown_text(no_fix))) fix_safe(s);

    const Targets targets = play ? Targets{.pc = true, .quest = false} : saved_targets(s);
    const bool    clean = ready_lines(s, targets).empty();
    heading(clean ? "Is it ready?" : ready_as_it_is(s, targets) ? "Can be exported" : "Not ready yet");
    if (clean) note(!problems_known(s) ? "Checking the map..." : nothing_left(s, targets) ? "Yes. Nothing is left to do." : "The lighting is still being worked on.");
    // The other lines are rows of the list below.
    std::vector<ReadyLine> not_listed;
    std::ranges::copy_if(ready_lines(s, targets), std::back_inserter(not_listed), [](const ReadyLine& line) { return !from_issue_row(line); });
    draw_ready_lines(s, not_listed);
    if (!play && !targets.quest) note("Only checked for PC, because Quest isn't ticked in Export.");
    if (source_changes_waiting()) {
        heading("Files that changed outside the editor");
        draw_source_changes(s);
    }
    if (targets.pc) draw_game_setup(s);

    ImGui::Spacing();
    ImGui::BeginChild("##problems", ImVec2(0, std::max(ImGui::GetContentRegionAvail().y, px(240))));
    draw_problems(s, list);
    ImGui::EndChild();
}

void draw_size_page(Shell& s) {
    const Targets                            targets = saved_targets(s);
    const std::shared_ptr<const ui::MapCost> cost = ui::map_cost_meter().snapshot();
    if (kit::Button("Measure again", kit::Kind::Secondary, kit::Size::Sm)) ui::map_cost_meter().refresh();
    draw_size(s, targets, cost.get());
    draw_numbers(s, targets.quest, cost.get());
}

void draw_quest_page(Shell& s) {
    draw_quest_notes(s, ui::map_cost_meter().snapshot().get());
    draw_quest_report(s);
}

void draw_changes_page(Shell& s) {
    draw_play_changes(s);
    draw_what_to_check(s);
}

struct Page {
    const char* id;
    const char* title;
    void (*draw)(Shell&);
};
constexpr std::array<Page, 4> kPages{{
    {"problems", "Problems", draw_problems_page},
    {"size", "Size", draw_size_page},
    {"quest", "On Quest", draw_quest_page},
    {"changes", "Since the last Play", draw_changes_page},
}};

void draw_body(Shell& s) {
    if (!s.session().is_open()) return note("Open a map first.");
    const auto  asked = std::ranges::find_if(kPages, [](const Page& page) { return window_page() == page.id; });
    const Page& shown = asked != kPages.end() ? *asked : kPages.front();
    kit::BeginSegmented("##pages", kit::Size::Md);
    for (const Page& page : kPages)
        if (kit::SegmentButton(ui::shown_text(page.title), &shown == &page)) set_window_page(page.id);
    kit::EndSegmented();
    ImGui::Spacing();
    shown.draw(s);
}

const WindowRegistration kCheckMap({.id = "check_map", .title = "Check map", .size = ImVec2(720, 640), .body = draw_body});

}  // namespace
}  // namespace echo::shell
