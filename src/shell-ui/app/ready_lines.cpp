#include "ready_lines.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <imgui.h>

#include <echo/scripting/toolchain_install.hpp>

#include "bake_ui.hpp"
#include "commands.hpp"
#include <ui/fix_catalog.hpp>
#include <ui/quest_library.hpp>
#include <ui/quest_pc_only.hpp>
#include "kit_imgui.hpp"
#include "lucide_icons.h"
#include "panels.hpp"
#include "play_export.hpp"
#include "play_panel.hpp"
#include "theme.hpp"
#include "ui_kit.hpp"
#include "cost_meter.hpp"
#include "validation_panel.hpp"
#include "viewport_tools.hpp"
#include <ui/finding_text.hpp>
#include <ui/map_cost.hpp>
#include <ui/ready_rules.hpp>
#include <ui/shell_layout.hpp>

namespace echo::shell {
namespace {
namespace fs = std::filesystem;

using ui::PreflightFix;
using ui::ReadyLighting;

// What the lines are made from; the words are rebuilt only when one of these moves.
struct Inputs {
    bool         open{}, quest_files{}, pc_tools_missing{}, by_itself{}, teams_apart{};
    LightingStep step{};
    std::string  detail;
    std::size_t  rows{};
    u64          publishes{}, side_edits{}, graphs{};
    std::string  map_name;
    std::shared_ptr<const ui::MapCost> quest_cost;   // only for a Quest map
    ui::QuestFit quest_fit;
    bool         operator==(const Inputs&) const = default;
};

struct Lines {
    std::optional<Inputs>      made_from;
    std::vector<ui::ReadyItem> items;
    std::vector<ReadyLine>     lines;
    std::vector<std::string>   on_pc_only;
};
std::array<Lines, 4> g_lines;   // by ticked targets

void refresh_inputs(Shell& s, Inputs& now) {
    const ui::EditorController&    c = s.controller;
    const script::ToolchainReport* pc_tools = toolchain_report();
    const LightingState&           light = lighting_state(s);
    now.open = s.session().is_open();
    now.quest_files = quest_files_set(s);
    now.pc_tools_missing = pc_tools != nullptr && pc_tools->state != script::ToolchainState::Ready;
    now.by_itself = play_settings().bake_before_play;
    now.teams_apart = c.validation().mode() == model::LevelMode::Arena;
    now.step = light.step;
    now.detail = light.detail;
    (void)issue_rows(s, ui::PreflightIntent::Export);
    now.rows = issue_rows_generation();
    now.publishes = c.counters().publishes;
    now.side_edits = c.counters().side_edits;
    const script::GraphStore* graphs = s.session().graphs().get();
    now.graphs = graphs ? graphs->revision() : 0;
    now.map_name = s.session().export_map_name();
}

ReadyLighting lighting_of(const LightingState& light) {
    switch (light.step) {
        case LightingStep::NotDone: return ReadyLighting::NotDone;
        case LightingStep::Changed: return ReadyLighting::Unfinished;
        case LightingStep::Running: return ReadyLighting::Running;
        case LightingStep::Failed: return light.detail.starts_with("Stopped") ? ReadyLighting::Unfinished : ReadyLighting::Quiet;
        case LightingStep::Done:
        case LightingStep::Checking: break;
    }
    return ReadyLighting::Quiet;
}

// A job's own outcome is the Export window's and the Log's to tell; tools and lighting have their own lines, and what
// nobody can fix is under Good to know.
bool said_elsewhere(const IssueRow& row) {
    static constexpr std::string_view kFamilies[] = {"PLAY.", "QUEST.EXPORT.", "SCR.TOOLCHAIN.", "SCR.UNCHECKED_PARTS", "BAKE."};
    const ui::FindingText             text = ui::finding_text(row.code);
    return row.severity == Severity::Info || row.gone || row.code == "VAL.EXPORT.BLOCKED" || text.neutral || text.note
           || std::ranges::any_of(kFamilies, [&](std::string_view family) { return row.code.starts_with(family); });
}

bool to_place(const IssueRow& row) {
    return row.severity == Severity::Info && (row.code == "VAL.COMBAT.OBJECTIVE_TO_PLACE" || row.code == "VAL.MODE.ARENA.TUBES");
}

// A fix that only selects opens the place like any problem without a fix.
bool only_shows(const IssueRow& row) { return !row.fix || row.fix->fix == PreflightFix::SelectAndFrame; }

bool has_place(const IssueRow& row) { return !row.actors.empty() || !row.graph.empty() || !row.go_to.empty(); }

std::vector<ui::ReadyProblem> problems_of(Shell& s, bool teams_apart) {
    std::vector<ui::ReadyProblem> out;
    const std::vector<IssueRow>&  rows = issue_rows(s, ui::PreflightIntent::Export);
    const model::SpawnShortfall&  spawns = s.controller.validation().spawn_shortfall();
    bool                          spawns_said = false;
    for (std::size_t i = 0; i < rows.size(); ++i) {
        const IssueRow& row = rows[i];
        const bool todo = to_place(row);
        if (!todo && said_elsewhere(row)) continue;
        const bool blocking = row.severity == Severity::Blocking;
        if (row.fix && row.fix->fix == PreflightFix::AddSpawns && !spawns.per_team.empty()) {
            if (spawns_said) continue;   // one press adds them all
            spawns_said = true;
            out.push_back({ui::spawns_missing_text(spawns, teams_apart), ui::spawns_missing(spawns) == 1 ? "Add it" : "Add them", blocking, i});
            continue;
        }
        const std::string label = !only_shows(row) ? row.fix_label : has_place(row) ? std::string("Show me") : std::string();
        const bool in_vain = row.code == "VAL.SCRIPT.TARGET" || row.code == "VAL.SCRIPT.NO_LIGHT" || row.code == "VAL.SCRIPT.NO_PART";
        out.push_back({row.message, label, blocking, i, todo, in_vain});
    }
    return out;
}

constexpr std::size_t kQuestRow = 0x8000;   // a row from here on is quest_findings()'s

bool quest_problem(const ui::PreflightFinding& f) { return f.severity != Severity::Info && !ui::finding_text(f.code).note; }

bool left_out(const ui::PreflightFinding& f) { return f.code == "QP.PC_ONLY_SCRIPT" || f.code == "QP.SCRIPT_MISSING" || f.code == "QP.DROPPED"; }

void add_quest_problems(const std::vector<ui::PreflightFinding>& findings, std::vector<ui::ReadyProblem>& out) {
    for (std::size_t i = 0; i < findings.size(); ++i) {
        const ui::PreflightFinding& f = findings[i];
        if (!quest_problem(f)) continue;
        out.push_back({f.message, f.actors.empty() ? std::string() : std::string("Show me"), f.severity == Severity::Blocking, kQuestRow + i});
    }
}

// The rows' generation goes along, so a line kept past a rebuild can't press another row's fix.
u64 row_arg(std::size_t row) { return (static_cast<u64>(issue_rows_generation()) << 16) | row; }

// The section of Map settings a problem without an object is about.
const char* map_section_of(const IssueRow& row) { return row.go_to == "Gamemode" ? "game_mode" : "general"; }

void show_place(Shell& s, const IssueRow& row) {
    if (dialog_is_open()) close_window(s);
    if (!row.actors.empty()) {
        s.controller.select(row.actors, ui::SelectMode::Replace);
        frame_selection(s);
        open_details(s, details_section_of(row.code));
    } else if (!row.graph.empty()) {
        open_issue_row(s, row);
    } else if (row.go_to == "Material" || row.go_to == "Content") {
        open_library(s, row.go_to == "Material" ? "materials" : "");
    } else {
        open_map_section(s, map_section_of(row));
    }
}

void fix_problem(Shell& s, u64 arg) {
    const std::vector<IssueRow>& rows = issue_rows(s, ui::PreflightIntent::Export);
    const std::size_t            index = arg & 0xFFFF;
    if (index >= kQuestRow) {
        const std::vector<ui::PreflightFinding> quest = quest_findings(ui::map_cost_meter().snapshot().get(), s.controller.document());
        if (index - kQuestRow < quest.size()) show_place(s, IssueRow{.code = quest[index - kQuestRow].code, .actors = quest[index - kQuestRow].actors});
        return;
    }
    if (index >= rows.size() || row_arg(index) != arg) return;
    const IssueRow row = rows[index];   // the fix rebuilds the rows
    if (only_shows(row)) return show_place(s, row);
    if (ui::is_navigation_fix(row.fix->fix) && dialog_is_open()) close_window(s);
    const Status done = apply_preflight_fix(s, *row.fix);
    if (!done.ok()) message(s, done.diagnostics().front().message);
}

void fix_quest_files(Shell& s, u64) { open_headset_window(s); }
void fix_script_tools(Shell& s, u64) { offer_script_tools(s); }
void fix_lighting(Shell& s, u64) { finish_lighting(s); }

ReadyLine line_of(const ui::ReadyItem& item) {
    ReadyLine line{.text = item.text, .fix_label = item.fix_label, .stops_it = item.stops_pc || item.stops_quest, .to_place = item.to_place,
                   .in_vain = item.in_vain};
    switch (item.fix) {
        case ui::ReadyFix::None: break;
        case ui::ReadyFix::QuestFiles: line.fix = fix_quest_files; break;
        case ui::ReadyFix::ScriptTools: line.fix = fix_script_tools; break;
        case ui::ReadyFix::FinishLighting: line.fix = fix_lighting; break;
        case ui::ReadyFix::Problem: line.fix = fix_problem, line.arg = row_arg(item.row); break;
    }
    return line;
}

const Lines& lines_for(Shell& s, Targets targets) {
    static Inputs now;
    refresh_inputs(s, now);
    now.quest_cost = targets.quest && now.open ? ui::map_cost_meter().snapshot() : nullptr;
    now.quest_fit = now.quest_cost != nullptr ? quest_fit_now() : ui::QuestFit{};

    Lines& kept = g_lines[(targets.pc ? 1u : 0u) | (targets.quest ? 2u : 0u)];
    if (kept.made_from == now) return kept;
    kept.made_from = now;
    kept.items.clear();
    kept.lines.clear();
    kept.on_pc_only.clear();
    if (!now.open) return kept;
    ui::ReadyFacts facts{.pc = targets.pc, .quest = targets.quest, .quest_files = now.quest_files,
                         .pc_tools_missing = now.pc_tools_missing, .lighting = lighting_of(lighting_state(s)),
                         .lighting_detail = now.detail, .lighting_by_itself = now.by_itself};
    if (now.pc_tools_missing)
        facts.has_scripts = ui::has_attached_scripts(s.controller.document(), s.session().graphs().get(), now.map_name);
    facts.problems = problems_of(s, now.teams_apart);
    const std::vector<ui::PreflightFinding> quest = quest_findings(now.quest_cost.get(), s.controller.document());
    add_quest_problems(quest, facts.problems);
    for (const ui::PreflightFinding& f : quest)
        if (left_out(f)) kept.on_pc_only.push_back(f.message);
    kept.items = ui::ready_items(facts);
    for (const ui::ReadyItem& item : kept.items) kept.lines.push_back(line_of(item));
    return kept;
}

}  // namespace

std::span<const ReadyLine> ready_lines(Shell& s, Targets targets) { return lines_for(s, targets).lines; }

bool from_issue_row(const ReadyLine& line) { return line.fix == fix_problem && (line.arg & 0xFFFF) < kQuestRow; }

bool target_stopped(Shell& s, Target target) {
    const bool quest = target == Target::Quest;
    return std::ranges::any_of(lines_for(s, {.pc = !quest, .quest = quest}).items,
                               [quest](const ui::ReadyItem& item) { return quest ? item.stops_quest : item.stops_pc; });
}

std::vector<ui::PreflightFinding> quest_findings(const ui::MapCost* cost, const model::Document& doc) {
    std::vector<ui::PreflightFinding> out;
    if (cost == nullptr) return out;
    for (const quest::QuestPreflightLine& line : cost->quest_preflight) {
        const ui::FindingText text = ui::finding_text(line.code);
        if (text.log_only) continue;
        ui::PreflightFinding f;
        f.severity = line.severity;
        f.code = line.code;
        // One code covers what is left out and what stops the export.
        const bool stops = line.code == "QP.DROPPED" && line.severity == Severity::Blocking;
        if (stops) f.code = "QP.DROPPED.STOPS";
        f.message = stops ? std::string("{object} can't go into a Quest map, so the Quest export stops. Remove it, or export for PC only.") : text.title;
        if (f.message.empty()) f.message = line.message;
        for (const u64 nodeid : line.nodeids)
            if (const model::Actor* actor = model::find_actor_by_nodeid(doc, ActorNameHash{nodeid})) f.actors.push_back(actor->id);
        // Several kinds of part can have the same thing to say.
        const auto said = std::ranges::find_if(out, [&](const ui::PreflightFinding& other) { return other.code == f.code && other.message == f.message; });
        if (said == out.end()) out.push_back(std::move(f));
        else said->actors.insert(said->actors.end(), f.actors.begin(), f.actors.end());
    }
    // Over its memory the lines above say so already.
    const ui::QuestFit fit = quest_fit_now();
    if (fit.verdict == ui::QuestFit::Verdict::LosesDetail || (fit.verdict == ui::QuestFit::Verdict::TooHeavy && cost->quest.memory_bytes <= cost->quest.ref_memory_bytes)) {
        ui::PreflightFinding f;
        f.severity = fit.verdict == ui::QuestFit::Verdict::TooHeavy ? Severity::Warning : Severity::Info;
        f.code = "QP.BUSIEST_SPOT";
        f.message = "Quest: " + fit.text;
        out.push_back(std::move(f));
    }
    for (ui::PreflightFinding& f : out) {
        std::ranges::sort(f.actors);
        const auto repeats = std::ranges::unique(f.actors);
        f.actors.erase(repeats.begin(), repeats.end());
        ui::name_objects(f, doc);
    }
    return out;
}

std::span<const std::string> stays_on_pc(Shell& s) { return lines_for(s, {.pc = false, .quest = true}).on_pc_only; }

bool combat_map_open(Shell& s) {
    if (!s.session().is_open()) return false;
    static std::string gametype;
    static u64         document = ~u64{}, publishes = ~u64{};
    static bool        combat = false;
    const std::string_view now = s.controller.play_preset().gametype;
    if (document == s.controller.document_generation() && publishes == s.controller.counters().publishes && gametype == now) return combat;
    document = s.controller.document_generation();
    publishes = s.controller.counters().publishes;
    gametype = now;
    const auto& level = s.session().settings();
    combat = ui::is_combat_map(s.controller.document(), gametype, level.level_name, level.parent_level_name.value_or(""));
    return combat;
}

Targets saved_targets(Shell& s) {
    // Both is what a map starts with, so Quest counts only once its files are here or when it is the only one ticked.
    const persist::ExportTargets saved = s.session().export_targets();
    return {.pc = saved.pc, .quest = saved.quest && (!saved.pc || quest_files_set(s))};
}

std::string_view details_section_of(std::string_view code) {
    static constexpr std::pair<std::string_view, std::string_view> kSections[] = {
        {"OBJ.NEED.TRIGGER.", "zone"},    {"OBJ.NEED.VOL.", "zone"},      {"OBJ.NEED.KILL.", "zone"}, {"OBJ.NEED.CHECKPOINT.", "zone"},
        {"OBJ.NEED.CAPTURE.", "zone"},    {"ZONE.", "zone"},                {"OBJ.NEED.", "behaviour"},     {"VAL.MOVER.", "behaviour"}, {"AUDIO.", "behaviour"},
        {"VAL.PARENT.", "position"},      {"PRE.GOAL.", "position"},      {"SCN.SHAPES.", "position"}, {"LIGHT.", "light"},
        {"MAT.", "look"},                 {"TEX.", "look"},               {"PRE.PROP.", "model"},      {"CANVAS.", "screen_text"},
        {"VIS.", "areas"},                {"VAL.PHYSICS.", "advanced"},
    };
    for (const auto& [family, section] : kSections)
        if (code.starts_with(family)) return section;
    return {};
}

std::size_t things_left(Shell& s, Targets targets) {
    const std::vector<ui::ReadyItem>& items = lines_for(s, targets).items;
    return items.size() - static_cast<std::size_t>(std::ranges::count_if(items, &ui::ReadyItem::to_place));
}

bool problems_known(Shell& s) { return preflight_answered(s, ui::PreflightIntent::Export, export_map_name_view(s)); }

bool nothing_left(Shell& s, Targets targets) {
    const LightingStep step = lighting_state(s).step;
    return things_left(s, targets) == 0 && problems_known(s) && step != LightingStep::Checking && step != LightingStep::Running;
}

bool ready_as_it_is(Shell& s, Targets targets) { return ui::ready_as_it_is(lines_for(s, targets).items); }

void draw_ready_lines(Shell& s, std::span<const ReadyLine> lines) {
    std::optional<ReadyLine> pressed;
    for (std::size_t i = 0; i < lines.size(); ++i) {
        const ReadyLine& line = lines[i];
        ImGui::PushID(static_cast<int>(i));
        const kit::Kind kind = line.stops_it ? kit::Kind::Primary : kit::Kind::Secondary;
        const float     button_w = line.fix ? kit::ButtonWidth(line.fix_label.c_str(), kind, kit::Size::Sm) : 0.f;
        const float     right = ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x;
        ImGui::AlignTextToFramePadding();
        ImGui::PushStyleColor(ImGuiCol_Text, line.stops_it ? tok::error : line.to_place ? tok::text_dim : tok::warn);
        kit::TextUnformatted(kit::text(line.stops_it ? ICON_LC_BAN : line.to_place ? ICON_LC_CIRCLE_PLUS : ICON_LC_TRIANGLE_ALERT));
        ImGui::PopStyleColor();
        ImGui::SameLine();
        const float text_x = ImGui::GetCursorPosX();
        if (line.fix) {
            ImGui::SetCursorPosX(right - button_w);
            if (kit::Button(ui::shown_text(line.fix_label), kind, kit::Size::Sm)) pressed = line;
            ImGui::SameLine();
            ImGui::SetCursorPosX(text_x);
            ImGui::AlignTextToFramePadding();
        }
        ImGui::PushTextWrapPos(right - button_w - px(12));
        kit::TextUnformatted(ui::shown_text(line.text));
        ImGui::PopTextWrapPos();
        ImGui::PopID();
    }
    if (pressed) pressed->fix(s, pressed->arg);
}

bool quest_files_set(Shell& s) {
    static fs::path                              folder;
    static bool                                  there = false;
    static std::chrono::steady_clock::time_point looked;
    const fs::path&                              opened = s.controller.quest_library().packages();
    const fs::path&                              now = opened.empty() ? s.settings.quest_packages : opened;
    const auto                                   time = std::chrono::steady_clock::now();
    if (now != folder || time - looked > std::chrono::seconds(2)) {
        std::error_code ec;
        folder = now;
        looked = time;
        there = !now.empty() && fs::exists(now, ec);
    }
    return there;
}

bool choose_quest_files(Shell& s) {
    ui::QuestLibrary&           library = s.controller.quest_library();
    const std::filesystem::path chosen = pick_folder(library.packages().empty() ? s.settings.quest_packages : library.packages());
    if (chosen.empty()) return false;
    const Status set = library.set_source(chosen, s.settings.corpus);
    for (const Diagnostic& d : set.diagnostics()) log(s, log_level(d), "Quest files: " + d.message);
    if (!set.ok()) message(s, set.diagnostics().front().message);
    return set.ok();
}

void offer_script_tools(Shell& s) {
    show_script_tools();
    open_window(s, "settings", "game");
    ask_toolchain_install();
}

}  // namespace echo::shell
