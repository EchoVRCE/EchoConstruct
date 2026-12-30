#include <ui/fix_catalog.hpp>

#include <algorithm>
#include <utility>

#include <echo/document-model/document.hpp>
#include <ui/finding_text.hpp>
#include <ui/fix_registry.hpp>

namespace echo::ui {
namespace {

using F = PreflightFix;

// Every key is a finding_text.tsv row (problems_list_tests checks it); each one's go_to or hint already sends the
// user to the place the fix opens.
constexpr std::array kCatalog{
    CatalogFix{"VIS.VACATED", F::SelectAndFrame, "Show the objects"},
    CatalogFix{"VIS.DYNAMIC_ESCAPES", F::SelectAndFrame, "Show the object"},
    CatalogFix{"VAL.SPAWN.PRIMARY", F::SelectAndFrame, "Show the spawn points"},
    CatalogFix{"VAL.PARENT.", F::SelectAndFrame, "Show the objects"},
    CatalogFix{"VAL.SPAWN.BAD_ID", F::SelectAndFrame, "Select and inspect", true},
    CatalogFix{"VAL.REF.", F::SelectAndFrame, "Select and inspect", true},
    CatalogFix{"PRE.PROP.NO_MODEL", F::SelectAndFrame, "Select and inspect", true},
    CatalogFix{"PRE.OBJECT.MISSING_COMPONENT", F::SelectAndFrame, "Select and inspect", true},
    CatalogFix{"PRE.GOAL.UNEVEN_SCALE", F::SelectAndFrame, "Select and inspect", true},
    CatalogFix{"SCN.SHAPES.SCALE", F::SelectAndFrame, "Select and inspect", true},
    CatalogFix{"SCR.", F::OpenGraphNode, "Open the script"},
    CatalogFix{"NET.GRAPH.", F::OpenGraphNode, "Open the script"},
    CatalogFix{"PLAY.NO_GAME", F::OpenPreferences, "Set the game folder"},
    CatalogFix{"BAKE.NO_STOCK", F::OpenPreferences, "Check the game files"},
    CatalogFix{"MAT.QUEST.UNKNOWN", F::OpenPreferences, "Add the Quest game files"},
};

bool key_matches(std::string_view key, std::string_view code) {
    return key.ends_with('.') ? code.starts_with(key) : code == key;
}

bool has_live_actor(const model::Document& doc, std::span<const ActorId> actors) {
    return std::ranges::any_of(actors, [&doc](ActorId id) { return model::find_actor(doc, id) != nullptr; });
}

bool can_attach(const CatalogFix& row, const PreflightFinding& f, const model::Document& doc) {
    switch (row.fix) {
        case F::SelectAndFrame: return has_live_actor(doc, f.actors);
        case F::OpenGraphNode: return !f.graph.empty();
        default: return true;
    }
}

}  // namespace

std::span<const CatalogFix> catalog_fixes() { return kCatalog; }

const CatalogFix* catalog_fix(std::string_view code) {
    const CatalogFix* best = nullptr;
    for (const CatalogFix& row : kCatalog) {
        if (key_matches(row.key, code) && (!best || row.key.size() > best->key.size())) best = &row;
    }
    return best;
}

bool is_navigation_fix(PreflightFix fix) noexcept {
    return fix == F::SelectAndFrame || fix == F::OpenGraphNode || fix == F::OpenPreferences || fix == F::NeedPick;
}

void attach_known_fixes(std::vector<PreflightFinding>& findings, const model::Document& doc) {
    attach_narrow_fixes(findings, doc);
    const bool overwrite = detail::g_problems_mutant == detail::ProblemsMutant::Overwrite;
    for (PreflightFinding& f : findings) {
        if (f.fix != F::None && !overwrite) continue;
        const CatalogFix* row = catalog_fix(f.code);
        if (!row || !can_attach(*row, f, doc)) continue;
        f.fix = row->fix;
        f.fix_label = std::string(row->label);
    }
}

PreflightFinding finding_of(Issue issue) {
    apply_finding_text(issue);
    PreflightFinding f;
    f.severity = issue.severity;
    f.code = std::move(issue.code);
    f.message = std::move(issue.message);
    f.details = std::move(issue.details);
    f.go_to = std::move(issue.go_to);
    if (issue.actor) f.actors.push_back(*issue.actor);
    return f;
}

std::vector<PreflightFinding> problem_list(std::vector<PreflightFinding> findings, std::span<const Issue> reported,
                                           const model::Document& doc) {
    findings.reserve(findings.size() + reported.size());
    std::erase_if(findings, [](const PreflightFinding& f) { return finding_text(f.code).log_only; });
    for (const Issue& issue : reported) {
        if (issue.of_action || finding_text(issue.code).log_only) continue;
        findings.push_back(finding_of(issue));
        name_objects(findings.back(), doc);
    }
    attach_registered_fixes(findings);
    attach_known_fixes(findings, doc);
    std::ranges::stable_sort(findings, [](const PreflightFinding& a, const PreflightFinding& b) { return a.severity > b.severity; });
    return findings;
}

std::array<std::size_t, 3> problem_counts(std::span<const PreflightFinding> findings) {
    std::array<std::size_t, 3> counts{};
    for (const PreflightFinding& f : findings) ++counts[static_cast<std::size_t>(f.severity)];
    return counts;
}

bool start_stops(std::span<const PreflightFinding> findings) {
    if (detail::g_problems_mutant == detail::ProblemsMutant::ClassicGate) {
        PreflightGate classic;
        return classic.holds(findings) || std::ranges::any_of(findings, blocks);
    }
    return std::ranges::any_of(findings, [](const PreflightFinding& f) { return blocks(f) || f.acknowledge; });
}

bool RecheckSchedule::should_run(const RecheckPoll& p) {
    if (p.changed) {
        if (changed_once_ && p.frame == last_change_frame_ + 1) ++streak_;
        else if (!changed_once_ || p.frame != last_change_frame_) streak_ = 1;   // a second change in one frame keeps the streak
        changed_once_ = true;
        last_change_frame_ = p.frame;
        last_change_ms_ = p.now_ms;
    }
    if (detail::g_problems_mutant == detail::ProblemsMutant::EveryEdit) return p.stale || p.force;
    if (!p.force) {
        if (p.gesture) {
            held_ = true;
            return false;
        }
        if (!p.stale) {
            held_ = false;
            return false;
        }
    }
    const bool spaced = !ran_once_ || p.now_ms - last_run_ms_ >= kSettleMs;
    bool run = p.force;
    if (!run) {
        if (held_) run = spaced;
        else if (streak_ < kStreamFrames && last_change_frame_ == p.frame) run = true;
        else if (last_change_frame_ < p.frame) run = spaced && p.now_ms - last_change_ms_ >= kSettleMs;
    }
    if (run) {
        held_ = false;
        ran_once_ = true;
        last_run_ms_ = p.now_ms;
    }
    return run;
}

}  // namespace echo::ui
