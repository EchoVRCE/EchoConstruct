#pragma once
// The Quest conversion report (QUEST_PLAN §3.2, §3.3): every row the Android export changes or drops, and every
// carry the headset has not verified, as one entry naming its §3.2 rule. Hard stops (§3.6) are the only Blocking
// path; everything else is Info or Warning.
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <echo_contracts.hpp>
#include <echo/quest/map_weight.hpp>

namespace echo::quest {

struct QuestLevelSummary;   // merge_report.hpp

inline constexpr std::string_view kQuestReportList = "quest_report.json";

enum class Step : u8 { Same, Converted, Dropped, Override };

std::string_view step_name(Step) noexcept;

struct ConversionEntry {
    Step        step{Step::Same};   // Same entries exist only with unverified = true
    bool        unverified{};       // E1, L-provisional and combat carries
    std::string rule;               // a code in quest_rule_codes()
    std::string family;             // "F9"; empty for an Override entry
    std::string subject;            // actor or asset display name
    u64         type{}, name{};     // PC row identity; level-wide entries carry the level row (key_level_wide)
    u64         actor{};            // the actor's nodeid; 0 when the entry names no actor
    u32         id{};               // 1-based position in json() order; set by assign_ids()
    std::string original, replacement, reason;
    Severity    severity{Severity::Info};   // must equal the rule's severity
    std::string go_to;
    u64         subject_id = 0;   // FW-HEXFIX 2.2: the object as an id; readers take it before `subject`
    foundation::IdKind subject_kind = foundation::IdKind::Object;
    std::vector<foundation::NameHole> name_holes;   // offsets into the Field below; filled by foundation::fill_names
    enum Field : u8 { Reason, Subject, Original, Replacement };   // NameHole::field
};
inline std::string& name_hole_text(ConversionEntry& e, u8 field) noexcept {
    switch (field) {
    case ConversionEntry::Subject: return e.subject;
    case ConversionEntry::Original: return e.original;
    case ConversionEntry::Replacement: return e.replacement;
    default: return e.reason;
    }
}

class ConversionReport;
}  // namespace echo::quest
namespace echo::foundation {
// In place, main thread only (FWR-116; P0b): every entry's and hard stop's holes. Call it before assign_ids(),
// since a filled subject moves the entry's sort key. A boundary never rebuilds the report.
void fill_names(quest::ConversionReport& report);
}  // namespace echo::foundation
namespace echo::quest {

class ConversionReport {
public:
    // Refuses (Blocking status, entry not added): Blocking severity, an unknown rule, a rule outside the entry's
    // family, a step or severity that differs from the rule's, and Same without unverified.
    Status add(ConversionEntry);
    void   hard_stop(Diagnostic);   // stored as Blocking whatever severity it arrives with

    std::span<const ConversionEntry> entries() const noexcept { return entries_; }
    std::span<const Diagnostic>      hard_stops() const& noexcept { return stops_; }
    std::vector<Diagnostic>          hard_stops() const&& { return stops_; }
    bool                             stopped() const noexcept { return !stops_.empty(); }

    // Sorts entries() into json() order and numbers them 1..n. Call before sharing the report.
    void assign_ids();
    // Gives every entry still keyed (0, 0) the level row's key (CGameLevelResource, level hash).
    void key_level_wide(u64 level_type, u64 level_name);
    // Product law, real names: each "0x" + 16-digit id in an entry's subject, original and replacement, and in a
    // stop's subject, becomes 'name' when `name_of` gives one. A subject still showing an id says no name exists for
    // it. Calling it again changes nothing; an empty `name_of` leaves the report as it is.
    void name_subjects(const std::function<std::string(u64)>& name_of);

    // Data beside the entries for the page a map maker reads, one per exported level; json() leaves it out.
    void add_summary(std::shared_ptr<const QuestLevelSummary> summary) { summaries_.push_back(std::move(summary)); }
    std::span<const std::shared_ptr<const QuestLevelSummary>> summaries() const noexcept { return summaries_; }

    // What the whole map weighs, all its levels together. Set again after each level: the last one counts.
    void set_map_weight(QuestMapWeight weight) { map_weight_ = std::move(weight); }
    const std::optional<QuestMapWeight>& map_weight() const noexcept { return map_weight_; }

    // Sorted, so insertion order never changes the bytes. Each entry's "id" is its 1-based position.
    std::string json() const;
    // kQuestReportList: the complete list, for bug reports. Written to a temporary file and renamed.
    Status write(const std::filesystem::path& export_dir) const;

private:
    std::vector<ConversionEntry> entries_;
    std::vector<Diagnostic>      stops_;
    std::vector<std::shared_ptr<const QuestLevelSummary>> summaries_;
    std::optional<QuestMapWeight> map_weight_;
    friend void foundation::fill_names(ConversionReport&);
};

// The entry's rule template with {subject}, {original}, {replacement} and {reason} filled in.
std::string render_entry(const ConversionEntry&);

}  // namespace echo::quest
