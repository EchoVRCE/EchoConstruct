#pragma once
// Preferences' rows as one table: which section each row sits in, its label and the words a search finds it by.
// Both frames draw the page from this table, so a row's nav entry, search hit and drawn place cannot disagree.
#include <bitset>
#include <optional>
#include <span>
#include <string_view>

#include "prefs_hooks.hpp"

namespace echo::shell {

inline constexpr std::size_t kPrefSectionCount = 9;

enum class PrefRow : u8 {
    GameFolder, MapsFolder, ExtractFolder, QuestFolder,
    Author, LaunchArgs, BakeBeforePlay,
    FullRebake,
    Compiler, CompilerSetup,
    AgentServer, ExportSkill,
    FieldOfView,
    Layout, Panels, AdvancedEverywhere, Autosave,
    UnbakedMovables, SkipVersionCheck,
    TextSize, ColourBlind, HighContrast, Mouse,
    Keys,
};
inline constexpr std::size_t kPrefRowCount = 24;

struct PrefRowInfo {
    PrefRow          row;
    PrefSection      section;
    std::string_view label;      // what the page shows
    std::string_view keywords;   // other words people search with, lower case
};

std::span<const PrefRowInfo> pref_rows();   // in drawing order
const PrefRowInfo&           pref_row(PrefRow);
const char*                  pref_section_title(PrefSection);

struct PrefMatches {
    std::bitset<kPrefRowCount>     rows;
    std::bitset<kPrefSectionCount> sections;
};
// Every word of `query` (case ignored) must appear in a row's label or keywords. An empty query matches everything.
PrefMatches match_prefs(std::string_view query);

// Must-fail switch for the Level and Preferences selftest: the two risky rows sit back under Play and Export.
inline bool g_mutant_prefs_lost_experimental = false;
// The section a row is drawn under: its table section, unless the mutant moves the risky rows.
PrefSection drawn_section(PrefRow);

}  // namespace echo::shell
