#include "prefs_search.hpp"

#include <array>

namespace echo::shell {
namespace {

using enum PrefRow;
using S = PrefSection;

constexpr std::array<PrefRowInfo, kPrefRowCount> kRows{{
    {GameFolder, S::Game, "Echo VR folder", "game install location path echovr steam oculus"},
    {MapsFolder, S::Game, "Maps folder", "export output where maps go installed"},
    {ExtractFolder, S::Game, "Extracted game files", "extract unpack corpus game data cache disk space"},
    {QuestFolder, S::Game, "Quest data folder", "quest standalone headset apk obb package"},
    {Author, S::PlayExport, "Author", "name credit creator maker"},
    {LaunchArgs, S::PlayExport, "Launch arguments", "command line options args start game flags"},
    {BakeBeforePlay, S::PlayExport, "Bake before Play", "lighting light automatic test run"},
    {FullRebake, S::Bake, "Full re-bake on export", "lighting light rebuild everything slow export"},
    {Compiler, S::Compiler, "Script compiler", "scripts visual studio build tools msvc toolchain c++ dll"},
    {CompilerSetup, S::Compiler, "Open the setup page", "first run setup wizard install"},
    {AgentServer, S::Agents, "AI assistant connection", "agents ai assistant claude mcp server connect client"},
    {ExportSkill, S::Agents, "Export skill...", "ai assistant claude skill docs files"},
    {FieldOfView, S::Camera, "Field of view", "fov camera viewport zoom angle degrees"},
    {Layout, S::Interface, "Layout", "classic new look window frame interface restart"},
    {Panels, S::Interface, "Panels", "simple full guided standard panel set density beginner"},
    {AdvancedEverywhere, S::Interface, "Always show the advanced fields", "inspector details more options expert"},
    {Autosave, S::Interface, "Autosave unsaved changes", "recovery crash backup automatic save minutes"},
    {UnbakedMovables, S::Experimental, "Allow unbaked imports as movables (experimental)", "risky models move movable unbaked import"},
    {SkipVersionCheck, S::Experimental, "Don't check the game version", "risky update mismatch version check skip"},
    {TextSize, S::Interface, "Text size", "font bigger larger smaller zoom scale readable accessibility"},
    {ColourBlind, S::Interface, "Colour-blind safe colours", "color colour blind deuteranopia protanopia palette accessibility red green"},
    {HighContrast, S::Interface, "High contrast", "contrast brighter text borders readable accessibility"},
    {Mouse, S::Interface, "Mouse", "invert y orbit fly speed camera look sensitivity"},
    {Keys, S::Keys, "Keyboard shortcuts", "keys hotkeys bindings rebind chord shortcut keyboard"},
}};

constexpr bool rows_in_enum_order() {
    for (std::size_t i = 0; i < kRows.size(); ++i)
        if (static_cast<std::size_t>(kRows[i].row) != i) return false;
    return true;
}
static_assert(rows_in_enum_order(), "pref_row() indexes kRows by PrefRow");
static_assert(static_cast<std::size_t>(PrefSection::Experimental) + 1 == kPrefSectionCount);

constexpr std::array<const char*, kPrefSectionCount> kSectionTitles{
    "Game files", "Play and Export", "Bake", "Script compiler", "AI assistant", "Camera", "Interface", "Keys", "Experimental"};

char lower(char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; }

bool contains_word(std::string_view text, std::string_view word) {
    if (word.size() > text.size()) return false;
    for (std::size_t at = 0; at + word.size() <= text.size(); ++at) {
        std::size_t i = 0;
        while (i < word.size() && lower(text[at + i]) == lower(word[i])) ++i;
        if (i == word.size()) return true;
    }
    return false;
}

bool row_matches(const PrefRowInfo& info, std::string_view query) {
    std::size_t at = 0;
    while (at < query.size()) {
        while (at < query.size() && query[at] == ' ') ++at;
        std::size_t end = at;
        while (end < query.size() && query[end] != ' ') ++end;
        const std::string_view word = query.substr(at, end - at);
        if (!word.empty() && !contains_word(info.label, word) && !contains_word(info.keywords, word)) return false;
        at = end;
    }
    return true;
}

}  // namespace

std::span<const PrefRowInfo> pref_rows() { return kRows; }

const PrefRowInfo& pref_row(PrefRow row) { return kRows[static_cast<std::size_t>(row)]; }

const char* pref_section_title(PrefSection section) { return kSectionTitles[static_cast<std::size_t>(section)]; }

PrefMatches match_prefs(std::string_view query) {
    PrefMatches matches;
    for (const PrefRowInfo& info : kRows) {
        if (!row_matches(info, query)) continue;
        matches.rows.set(static_cast<std::size_t>(info.row));
        matches.sections.set(static_cast<std::size_t>(drawn_section(info.row)));
    }
    return matches;
}

PrefSection drawn_section(PrefRow row) {
    if (g_mutant_prefs_lost_experimental && (row == UnbakedMovables || row == SkipVersionCheck)) return PrefSection::PlayExport;
    return pref_row(row).section;
}

}  // namespace echo::shell
