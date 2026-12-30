#pragma once
// The Quest conversion report as the editor shows it (QUEST_EXPORT_DESIGN §6): the last report a job handed over,
// its counts and groups, the report's warnings as Checks findings, and quest_fix_table()'s fixes, each one undo
// step through persist::author_set_quest_overrides. The report window, the Checks panel, the Inspector and the
// agent's quest.report / quest.fix all read and fix through here, so the GUI and the assistant cannot differ.
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <echo/quest/merge_report.hpp>
#include <echo/quest/report.hpp>
#include <ui/preflight.hpp>
#include <ui/quest_fix_table.hpp>

namespace echo::ui {

class EditorController;

enum class QuestReportKind : u8 { Export, Prediction };

struct QuestReportSnapshot {
    std::shared_ptr<const quest::ConversionReport> report;   // null until a Quest export or check finished
    QuestReportKind       kind{QuestReportKind::Export};
    std::string           level;
    std::filesystem::path folder;    // the written Quest file; empty when there is none
    std::string           as_of;     // "14:05", local time of the hand-over
    u64                   generation{};   // bumps on every hand-over
};

// Main thread. The Play panel's and the agent's job polls hand each finished Quest report over.
void publish_quest_report(std::shared_ptr<const quest::ConversionReport>, QuestReportKind, std::string level,
                          std::filesystem::path folder);
const QuestReportSnapshot& last_quest_report() noexcept;
void                       clear_quest_report();

struct QuestReportCounts {
    u32 converted{}, dropped{}, overrides{}, unverified{}, cosmetics{}, warnings{}, hard_stops{};
};
QuestReportCounts count_quest_report(const quest::ConversionReport&);
// "14 converted · 3 dropped · 2 cosmetics unverified"; hard stops lead; "Nothing changes on Quest" when empty.
std::string quest_report_summary(const QuestReportCounts&);

// The report window's groups, in display order.
enum class QuestReportGroup : u8 { Dropped, Converted, Unverified, Override };
inline constexpr std::size_t kQuestReportGroups = 4;
QuestReportGroup quest_report_group(const quest::ConversionEntry&) noexcept;
std::string_view quest_report_group_title(QuestReportGroup) noexcept;
std::string_view quest_report_group_note(QuestReportGroup) noexcept;   // one plain sentence under the heading
std::string_view quest_family_title(std::string_view family);         // FamilyRules::title; "" when unknown
// Indexes into entries(): by group, then warnings before notes, then family title, then id.
std::vector<u32> quest_report_order(const quest::ConversionReport&);

// Every row for `code`, in table order; a code with no one-click fix has one row of kind None.
std::span<const QuestFix> quest_fixes_for(std::string_view code);
const QuestFix*           find_quest_fix(std::string_view code, std::string_view fix_key);
// The row's hint with {reason}, {subject}, {original} and {replacement} filled from the entry.
std::string quest_fix_hint(const QuestFix&, const quest::ConversionEntry&);
// A defect line per quest_rule_codes() code without a row, per row naming an unknown code, per row out of order,
// per code with a None row beside a fix, per duplicate (code, fix_key) and per fix row without a label.
std::vector<std::string> check_quest_fix_table(std::span<const QuestFix>);

// Why another model on Quest can't be chosen for this object; null when it can. An ordinary prop's model is part of the
// level itself, and the Quest export stops on another one for it (QUEST.EMIT.REPLACE_STATIC).
const char* why_no_quest_model(const model::Actor&);

// What a fix needs beyond the entry: the model drawn instead (Replace model) or the cap in pixels (texture cap).
struct QuestFixChoice {
    u64 asset{};
    u32 texture_cap{};
};
inline constexpr u32 kQuestTextureCaps[] = {2048, 1024, 512, 256};
bool quest_fix_needs_choice(PreflightFix) noexcept;   // QuestReplaceModel, QuestTextureCap
bool quest_fix_edits_layer(PreflightFix) noexcept;    // every Quest fix but OpenScriptCompilerSettings

// The override layer after the fix. Refuses QUEST.FIX.NONE (no one-click fix), QUEST.FIX.NOT_LAYER (opens a page),
// QUEST.FIX.NO_SUBJECT (the entry names no object or texture), QUEST.FIX.CHOICE (a missing or invalid choice) and
// QUEST.FIX.STALE (the layer already says so: export again to refresh the report).
Result<model::QuestOverrides> quest_fix_layer(const model::QuestOverrides&, const quest::ConversionEntry&, const QuestFix&,
                                              const QuestFixChoice& = {});
// quest_fix_layer committed as one journal entry labelled with the fix. The report's buttons, the Checks panel and
// the agent's quest.fix all call it.
Status apply_quest_fix(EditorController&, const quest::ConversionEntry&, const QuestFix&, const QuestFixChoice& = {});

// The report's warnings and hard stops as Checks findings: code = rule, message = the rendered entry, hint = the
// first fix row's, actors = the entry's actor when the document has it, fix / alt_fix = the entry's fixes.
std::vector<PreflightFinding> quest_report_findings(const quest::ConversionReport&, const model::Document&);
// The last report's entry a finding was made from (same code and message); null once the report changed.
const quest::ConversionEntry* quest_entry_of(const PreflightFinding&);
// ui::apply_fix's Quest cases: a layer fix applies at once; a fix that needs a choice or opens a page is queued
// for the report window (take_quest_fix_request), as Drive mover opens its pickers.
Status apply_quest_finding_fix(EditorController&, const PreflightFinding&);

// Keep separate on Quest, for one object or a selection, as one undo step. No change: nothing is committed.
Status set_keep_separate(EditorController&, std::span<const ActorNameHash> objects, bool separate);
bool   keeps_separate(const model::QuestOverrides&, ActorNameHash object) noexcept;
model::QuestOverrides with_keep_separate(model::QuestOverrides, std::span<const ActorNameHash> objects, bool separate);
// "Keep full size" beside a texture the export reduced (QuestLevelSummary::textures), one undo step.
Status keep_texture_full_size(EditorController&, u64 texture);

struct QuestFixRequest {
    PreflightFix           kind{PreflightFix::None};
    quest::ConversionEntry entry;
};
void                           request_quest_fix_choice(QuestFixRequest);
std::optional<QuestFixRequest> take_quest_fix_request();

// The worlds the Quest export page offers. Lowspec stays hidden until the rebase that reads it exists (UXB-X03).
std::span<const model::QuestWorld> quest_world_choices() noexcept;

namespace detail {
inline bool g_quest_fix_two_entries = false;     // mutant fix-two-journal-entries
inline bool g_quest_world_lowspec_shown = false;   // mutant lowspec-world-visible
}  // namespace detail

}  // namespace echo::ui
